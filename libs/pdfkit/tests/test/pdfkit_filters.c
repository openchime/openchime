/* pdfkit's filters (docs/details/PDFKIT.md §4): filters.pdf's object 5 lists streams, each
 * with the bytes it must give. */

#include "pdfpage.h"
#include "pk/pdfkit.priv.h"

static void test_filters(void) {
    size_t n = 0, px_n = 0;
    uint8_t *d = fixture("filters.pdf", &n), *px = NULL;
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    pk_document *doc = pk_open_document(c, d, n, NULL, &e);
    CHECK(doc != NULL);
    if (!doc) return;
    pk_obj ref = { .type = PK_REF };
    ref.u.ref.num = 5;
    pk_obj *list = pk_resolve(doc, &ref);
    CHECK(pk_len(list) == 3 * 19);
    for (int i = 0; i + 2 < pk_len(list); i += 3) {
        const char *name = pk_at(doc, list, i)->u.str.s;
        pk_obj *s = pk_at(doc, list, i + 1), *w = pk_at(doc, list, i + 2);
        pk_imginfo a = { .w = 48, .h = 48 };
        size_t gn = 0, wn = 0;
        uint8_t *got = pk_load_stream(doc, s, 0, &gn, &a), *want = w->type == PK_STREAM ? pk_load_stream(doc, w, 0, &wn, NULL) : NULL;
        int ok = got != NULL;
        if (ok && want) ok = gn == wn && memcmp(got, want, gn) == 0;
        else if (ok) {                                    /* a lossy one: near the picture the lossless ones are */
            long off = 0;
            ok = gn == px_n && px;
            for (size_t k = 0; ok && k < gn; k++) off += labs((long)got[k] - px[k]);
            ok = ok && off < (long)gn * 12;
        }
        if (strcmp(name, "png predictors") == 0) { px = malloc(gn); px_n = gn; if (px && got) memcpy(px, got, gn); }
        if (!ok) printf("  %s: %zu bytes, %zu wanted\n", name, gn, wn);
        CHECK(ok);
        pk_free(c, a.alpha);
        pk_free(c, got);
        pk_free(c, want);
    }
    free(px);
    pk_drop_document(doc);
    CHECK(pk_bytes_held(c) == 0);
    pk_drop_context(c);
    free(d);
}

int run_pdfkit_filters_tests(void) {
    printf("pdfkit_filters: Flate, LZW, hex, 85, run length, DCT, CCITT, JBIG2, JPEG 2000, predictors\n");
    test_filters();
    return failures;
}
