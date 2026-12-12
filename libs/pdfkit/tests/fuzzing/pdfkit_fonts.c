/* Harness: the font files pdfkit reads (libs/pdfkit/src/pk/pdfkit.truetype.c, pdfkit.cff.c, pdfkit.type1.c) and
 * CMaps (pdfkit.cmap.c). The first byte says which; the rest is the file. */

#include "pdfkit_fuzz.h"
#include "pk/pdfkit.priv.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len) {
    uint64_t n;
    if (!len) return 0;
    int kind = data[0] % 5;
    const uint8_t *f = data + 1;
    len--;
    pk_context *c = pk_fuzz_context(&n, 4000);
    if (kind == 4) {
        pk_arena a = { c, NULL };
        const char *use[1] = { NULL };
        pk_cmap *m = pk_read_cmap(c, &a, NULL, f, len, use);
        if (m) {
            pk_buf b = { 0 };
            pk_pack_cmap(c, m, use[0], &b);
            pk_buf_drop(c, &b);
            for (const uint8_t *p = f, *e = f + (len < 64 ? len : 64); p < e; ) {
                uint32_t code;
                int cid, k = pk_cmap_next(m, &p, e, &code, &cid);
                if (k < 1 || k > 4 || cid < 0 || cid > 0xFFFF || p > e) abort();
            }
        }
        pk_arena_drop(&a);
    } else {
        pk_face *t = kind == 0 ? pk_truetype_open(c, f, len, 0) : kind == 1 ? pk_cff_open(c, f, len) : kind == 2 ? pk_type1_open(c, f, len) : pk_opentype_cff(c, f, len);
        if (t) {
            static const char *const NAME[] = { "A", "B", "C", "space", "Aacute", ".notdef" };
            for (int i = 0; i < 24; i++) {
                int g = i < 12 ? i : i < 18 ? t->by_name(t, NAME[i - 12]) : i == 18 ? t->by_code(t, 65) : i == 19 ? t->by_unicode(t, 0x42) : i == 20 ? t->by_cid(t, 30) : i * 1000;
                pk_path p = { .ctx = c };
                (void)t->outline(t, g, &p);
                double a = t->advance(t, g);
                if (a != a) abort();
                pk_path_drop(&p);
            }
            t->drop(t);
        }
    }
    pk_fuzz_done(c, "pdfkit_fonts");
    return 0;
}
