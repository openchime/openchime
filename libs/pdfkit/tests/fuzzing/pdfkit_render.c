/* Harness: a file's first page drawn (libs/pdfkit/src/pk/pdfkit.interp.c and all it draws with), to pixels and,
 * for half the inputs, through a display list. Text that is not embedded has no stand-in here. */

#include "pdfkit_fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len) {
    uint64_t n;
    pk_context *c = pk_fuzz_context(&n, 2000);
    pk_err e = PK_OK;
    pk_document *d = pk_open_document(c, data, len, NULL, &e);
    pk_page *p = d ? pk_load_page(d, 0, &e) : NULL;
    pk_pixmap *m = p ? pk_new_pixmap(c, 96, 96, &e) : NULL;
    if (m) {
        pk_rect r = pk_bound_page(p);
        pk_matrix z = pk_scale(96 / (r.x1 > 1 ? r.x1 : 1), 96 / (r.y1 > 1 ? r.y1 : 1));
        pk_device *v = pk_new_draw_device(c, m);
        if (len & 1) {
            pk_display_list *l = pk_new_display_list(c);
            pk_device *k = l ? pk_new_list_device(c, l) : NULL;
            if (k) (void)pk_run_page(p, k, pk_identity);
            pk_drop_device(k);
            if (l) (void)pk_run_display_list(l, v, z);
            pk_drop_display_list(l);
        } else (void)pk_run_page(p, v, z);
        pk_drop_device(v);
        pk_drop_pixmap(c, m);
    }
    pk_drop_page(p);
    pk_drop_document(d);
    pk_fuzz_done(c, "pdfkit_render");
    return 0;
}
