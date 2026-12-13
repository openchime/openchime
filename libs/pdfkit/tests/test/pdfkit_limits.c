/* pdfkit's bounds (docs/details/PDFKIT.md §7): bytes, depth, work and pixels, each with its own
 * code, and what it cannot read left out and counted. */

#include "pdfpage.h"

static size_t page_of(char *o, size_t cap, const char *content, const char *res) {
    return (size_t)snprintf(o, cap, "%%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj "
                                    "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 100 100]/Contents 4 0 R/Resources<<%s>>>>endobj 4 0 obj<</Length %zu>>stream\n%s\nendstream endobj\n"
                                    "5 0 obj<</Type/XObject/Subtype/Form/BBox[0 0 100 100]/Resources<</XObject<</F 5 0 R>>>>/Length 5>>stream\n/F Do\nendstream endobj\ntrailer<</Root 1 0 R>>", res, strlen(content), content);
}

/* How drawing it ends under these limits. */
static pk_err ends(const char *content, const char *res, const pk_limits *l, unsigned *left) {
    static char d[70000];
    size_t n = page_of(d, sizeof d, content, res);
    pk_context *c = pk_new_context(l);
    pk_err e = PK_OK;
    pk_pixmap *m = draw(c, (const uint8_t *)d, n, NULL, 1, 0, &e, left);
    if (m) pk_drop_pixmap(c, m);
    CHECK(pk_bytes_held(c) == 0);
    pk_drop_context(c);
    return e;
}

/* Says stop at the third time of asking. */
static int third(void *n) { return ++*(int *)n >= 3; }

/* What a page takes is counted in steps, the same every time it is drawn: allowed as many it
 * is drawn, allowed one fewer it is not. */
static void test_work(void) {
    static char many[60000];
    size_t n = 0;
    while (n + 40 < sizeof many) n += (size_t)snprintf(many + n, sizeof many - n, "0 0 m 100 100 l 50 0 l f\n");
    static char d[70000];
    uint64_t took[2] = { 0, 0 };
    for (int k = 0; k < 2; k++) {
        size_t len = page_of(d, sizeof d, many, "");
        pk_context *c = pk_new_context(NULL);
        pk_err e = PK_OK;
        pk_pixmap *m = draw(c, (const uint8_t *)d, len, NULL, 1, 0, &e, NULL);
        CHECK(m && e == PK_OK);
        if (m) pk_drop_pixmap(c, m);
        took[k] = pk_work_done(c);
        pk_drop_context(c);
    }
    CHECK(took[0] > 2000 && took[0] == took[1]);                                         /* a couple of thousand shapes */
    pk_limits l = { .max_work = took[0] };
    CHECK(ends(many, "", &l, NULL) == PK_OK);
    l.max_work--;
    CHECK(ends(many, "", &l, NULL) == PK_E_WORK);
    /* The caller's word, asked while it draws. */
    int asked = 0;
    pk_limits s = { .stop = third, .stop_ctx = &asked };
    CHECK(ends(many, "", &s, NULL) == PK_E_STOPPED && asked == 3);
}

static void test_depth(void) {
    static char deep[4000];
    size_t n = 0;
    for (int i = 0; i < 200; i++) n += (size_t)snprintf(deep + n, sizeof deep - n, "[");
    snprintf(deep + n, sizeof deep - n, " 0 d");
    CHECK(ends(deep, "", NULL, NULL) == PK_E_DEPTH);
    CHECK(ends("/F Do", "/XObject<</F 5 0 R>>", NULL, NULL) == PK_E_DEPTH);              /* a form that draws itself */
}

/* Pages that are each other's parent, with nothing to inherit: no way up for ever. */
static void test_parents_in_a_ring(void) {
    static const char D[] = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1/Parent 3 0 R>>endobj "
                            "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 100 100]/Contents 4 0 R>>endobj 4 0 obj<</Length 30>>stream\n0 0 1 rg 0 0 100 100 re f\nendstream endobj trailer<</Root 1 0 R>>";
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    pk_pixmap *m = draw(c, (const uint8_t *)D, sizeof D - 1, NULL, 1, 0, &e, NULL);
    CHECK(m && e == PK_OK && dot(m, 50, 50, 0, 0, 255));
    if (m) pk_drop_pixmap(c, m);
    pk_drop_context(c);
}

static void test_bytes(void) {
    pk_limits l = { .max_bytes = 1 << 20 };
    CHECK(ends("1 0 0 rg 0 0 50 50 re f", "", &l, NULL) == PK_OK);
    /* Zeros that deflate to nothing and unpack to 64 MB. */
    size_t n = 0;
    uint8_t *d = fixture("bomb.pdf", &n);
    l.max_bytes = 4u << 20;
    pk_context *c = pk_new_context(&l);
    pk_err e = PK_OK;
    pk_pixmap *m = draw(c, d, n, NULL, 1, 0, &e, NULL);
    CHECK(d && e == PK_E_MEMORY && pk_bytes_held(c) <= l.max_bytes);
    if (m) pk_drop_pixmap(c, m);
    CHECK(pk_bytes_held(c) == 0);
    pk_drop_context(c);
    free(d);
}

static void test_pixels(void) {
    pk_limits l = { .max_pixels = 10000 };
    pk_context *c = pk_new_context(&l);
    pk_err e = PK_OK;
    CHECK(pk_new_pixmap(c, 101, 100, &e) == NULL && e == PK_E_SIZE && pk_bytes_held(c) == 0);
    CHECK(pk_new_pixmap(c, 1 << 30, 1 << 30, &e) == NULL && e == PK_E_SIZE);
    CHECK(pk_new_pixmap(c, 0, 5, &e) == NULL && e != PK_OK);
    pk_pixmap *m = pk_new_pixmap(c, 100, 100, &e);
    CHECK(m && e == PK_OK);
    if (m) pk_drop_pixmap(c, m);
    pk_drop_context(c);
}

static void test_left_out(void) {
    unsigned left = 0;
    CHECK(ends("1 0 0 rg 0 0 50 50 re f", "", NULL, &left) == PK_OK && left == 0);
    CHECK(ends("/No Do /No gs 1 0 0 rg /No sh 0 0 50 50 re f", "", NULL, &left) == PK_OK && left == 2);
    CHECK(ends("/No cs 0 0 50 50 re f", "", NULL, &left) == PK_OK && left == 1);
    /* Nonsense between the operators is passed over, and what follows still drawn. */
    static char d[4000];
    size_t n = page_of(d, sizeof d, ">> ) ] 5 zz } endobj q Q Q Q 0 0 1 rg 0 0 100 100 re f", "");
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    pk_pixmap *m = draw(c, (const uint8_t *)d, n, NULL, 1, 0, &e, NULL);
    CHECK(m && e == PK_OK && dot(m, 50, 50, 0, 0, 255));
    if (m) pk_drop_pixmap(c, m);
    pk_drop_context(c);
}

int run_pdfkit_limits_tests(void) {
    printf("pdfkit_limits: the work, depth, bytes, pixels, what is left out\n");
    test_work();
    test_depth();
    test_parents_in_a_ring();
    test_bytes();
    test_pixels();
    test_left_out();
    return failures;
}
