/* What pdfkit's suites share: a fixture read, a page drawn, and the picture checked
 * against the one committed beside it. Header-only. */
#ifndef PK_TEST_PDFPAGE_H
#define PK_TEST_PDFPAGE_H

#include <sys/stat.h>

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#include "check.h"
#include "pk/pdfkit.h"
#include "testenv.h"

#define FIXTURES "libs/pdfkit/tests/test/data"

static OC_UNUSED uint8_t *slurp(const char *rel, size_t *n) {
    char p[PATH_MAX];
    uint8_t *b = NULL;
    *n = 0;
    oc_test_tree_path(rel, p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (b = malloc((size_t)ftell(f) + 1))) {
        long l = ftell(f);
        rewind(f);
        *n = fread(b, 1, (size_t)l, f);
    }
    fclose(f);
    return b;
}
static OC_UNUSED uint8_t *fixture(const char *name, size_t *n) {
    char rel[PATH_MAX];
    snprintf(rel, sizeof rel, FIXTURES "/%s", name);
    return slurp(rel, n);
}

/* The first page at `scale`, on white; through a display list when asked. NULL with *err. */
static OC_UNUSED pk_pixmap *draw(pk_context *c, const uint8_t *d, size_t n, const char *password, double scale, int listed, pk_err *err, unsigned *skipped) {
    pk_document *doc = pk_open_document(c, d, n, password, err);
    pk_page *pg = doc ? pk_load_page(doc, 0, err) : NULL;
    pk_pixmap *m = NULL;
    if (pg) {
        pk_rect r = pk_bound_page(pg);
        m = pk_new_pixmap(c, (int)(r.x1 * scale + 0.999), (int)(r.y1 * scale + 0.999), err);
    }
    if (m) {
        pk_clear_pixmap(m, 255, 255, 255, 255);
        pk_device *v = pk_new_draw_device(c, m);
        if (listed) {
            pk_display_list *l = pk_new_display_list(c);
            pk_device *r = pk_new_list_device(c, l);
            *err = pk_run_page(pg, r, pk_identity);
            pk_drop_device(r);
            if (!*err) *err = pk_run_display_list(l, v, pk_scale(scale, scale));
            pk_drop_display_list(l);
        } else *err = pk_run_page(pg, v, pk_scale(scale, scale));
        pk_drop_device(v);
    }
    if (pg && skipped) *skipped = pk_page_skipped(pg);
    pk_drop_page(pg);
    pk_drop_document(doc);
    return m;
}

/* Is it, as a PNG, data/<name>.png to the byte? One that is not is left in build/pdfkit/
 * for looking at, and is what replaces the committed one when a change was meant. */
static OC_UNUSED int same_picture(const pk_pixmap *m, const char *name) {
    size_t n = 0, was_n = 0;
    char rel[256], out[PATH_MAX];
    if (!m) return 0;
    void *png = tdefl_write_image_to_png_file_in_memory(m->samples, m->w, m->h, 4, &n);
    snprintf(rel, sizeof rel, "%s.png", name);
    uint8_t *was = fixture(rel, &was_n);
    int same = png && was && n == was_n && memcmp(png, was, n) == 0;
    if (!same && png) {
        oc_test_tree_path("build", out, sizeof out);
        strncat(out, "/pdfkit", sizeof out - strlen(out) - 1);
        mkdir(out, 0755);
        snprintf(out + strlen(out), sizeof out - strlen(out), "/%s.png", name);
        FILE *f = fopen(out, "wb");
        if (f) { fwrite(png, 1, n, f); fclose(f); printf("  %s is not as committed: see %s\n", name, out); }
    }
    mz_free(png);
    free(was);
    return same;
}

static OC_UNUSED int dot(const pk_pixmap *m, int x, int y, int r, int g, int b) { const uint8_t *p = m->samples + 4 * ((size_t)y * (size_t)m->w + (size_t)x); return p[0] == r && p[1] == g && p[2] == b && p[3] == 255; }

/* One fixture drawn at 1.5 its size and compared, with nothing in it left out. */
static OC_UNUSED int page_is(const char *name, pk_data find, void *data, int listed) {
    char rel[320];
    size_t n = 0;
    pk_err err = PK_OK;
    unsigned left = 0;
    snprintf(rel, sizeof rel, "%s.pdf", name);
    uint8_t *d = fixture(rel, &n);
    pk_context *c = pk_new_context(NULL);
    if (!d || !c) { free(d); pk_drop_context(c); return 0; }
    if (find) pk_set_data(c, find, data);
    pk_pixmap *m = draw(c, d, n, NULL, 1.5, listed, &err, &left);
    int ok = m && !err && !left && same_picture(m, name);
    if (err || left) printf("  %s: error %d, %u left out\n", name, err, left);
    if (m) pk_drop_pixmap(c, m);
    if (pk_bytes_held(c)) { printf("  %s: %zu bytes still held\n", name, pk_bytes_held(c)); ok = 0; }
    pk_drop_context(c);
    free(d);
    return ok;
}

#endif /* PK_TEST_PDFPAGE_H */
