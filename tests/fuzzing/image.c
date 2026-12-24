/* Harness: the image-preview decoders (ARCH-137, libs/openchimed/src/ocd/preview.c) -- the
 * daemon's first parser of untrusted media. The input is taken as an uploaded
 * file and made into previews under boxes small enough that a JPEG, PNG, WebP or PDF
 * of any size is decoded rather than passed as small, with the pixel cap low so
 * a header claiming a huge image is refused there. What must hold: the answer
 * is one of the statuses; a made preview has both rungs, each an image its own
 * header reads back at the size it claims; a refused one holds no rung. The
 * corpus is a small JPEG, PNG and WebP of each kind. */

#include "fuzz.h"
#include "ocd/preview.h"

#define H "image"

int oc_fuzz_image(const uint8_t *data, size_t len) {
    ocd_preview_limits lim;
    ocd_preview_limits_default(&lim);
    lim.inline_px = 16;
    lim.expanded_px = 40;
    lim.max_bytes = 1u << 20;
    lim.max_pixels = 1u << 20;
    uint32_t w, h;
    (void)ocd_preview_probe(data, len, &w, &h);
    ocd_preview_set s;
    ocd_preview_status st = ocd_preview_make(data, len, &lim, &s);
    if (st < OCD_PREVIEW_MADE || st > OCD_PREVIEW_NO_MEMORY) OC_FUZZ_BROKEN(H, "an answer that is no status");
    if (st == OCD_PREVIEW_MADE) {
        for (int r = 0; r < OCD_PREVIEW_RUNGS; r++) {
            if (!s.rung[r].data || !s.rung[r].len) OC_FUZZ_BROKEN(H, "a made preview without a rung");
            if (ocd_preview_probe(s.rung[r].data, s.rung[r].len, &w, &h) != 0 ||
                w != s.rung[r].width || h != s.rung[r].height)
                OC_FUZZ_BROKEN(H, "a rung that is not the image it claims");
        }
    } else if (s.rung[0].data || s.rung[1].data) {
        OC_FUZZ_BROKEN(H, "a refused preview that holds a rung");
    }
    ocd_preview_set_free(&s);
    /* One page of it, where it is a PDF: the last byte says which of the first few. */
    if (s.format == OCD_IMG_PDF) {
        ocd_preview_rung r;
        uint32_t pages;
        st = ocd_preview_page(data, len, &lim, len ? data[len - 1] % 4 : 0, &r, &pages);
        if ((st == OCD_PREVIEW_MADE) != (r.data != NULL)) OC_FUZZ_BROKEN(H, "a page made without a picture, or not made and with one");
        if (st == OCD_PREVIEW_MADE && (!pages || ocd_preview_probe(r.data, r.len, &w, &h) != 0 || w != r.width || h != r.height))
            OC_FUZZ_BROKEN(H, "a page that is not the image it claims");
        free(r.data);
    }
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_image(data, size); }
