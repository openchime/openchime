/* Harness: pdfkit opening a file (libs/pdfkit/src/pk/pdfkit.parse.c, pdfkit.crypt.c): its cross-references,
 * its repair, every object it has, and its first pages' boxes. */

#include "pdfkit_fuzz.h"
#include "pk/pdfkit.priv.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len) {
    uint64_t n;
    pk_context *c = pk_fuzz_context(&n, 2000);
    pk_err e = PK_OK;
    pk_document *d = pk_open_document(c, data, len, len & 1 ? "user" : NULL, &e);
    if (!d && e == PK_OK) abort();
    if (d) {
        pk_obj ref = { .type = PK_REF };
        for (int i = 0; i < 40; i++) {
            ref.u.ref.num = i;
            pk_obj *o = pk_resolve(d, &ref);
            for (int k = 0; k < pk_len(o) && k < 40; k++) (void)pk_at(d, o, k);
        }
        int np = pk_count_pages(d);
        for (int i = -1; i <= np && i < 4; i++) {
            pk_page *p = pk_load_page(d, i, &e);
            if (p) { pk_rect r = pk_bound_page(p); if (i < 0 || i >= np || r.x0 != 0 || r.y0 != 0 || !(r.x1 > 0) || !(r.y1 > 0)) abort(); }
            pk_drop_page(p);
        }
    }
    pk_drop_document(d);
    pk_fuzz_done(c, "pdfkit_parse");
    return 0;
}
