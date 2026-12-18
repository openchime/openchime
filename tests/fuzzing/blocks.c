/* Harness: Block Kit (oct_blocks_parse, oct_blocks_view_parse), as the daemon
 * reads an app's blocks and the clients read what it stored: strict and not,
 * on each surface, and each block's text form and choices from what was read.
 * None crashes; one accepted keeps to its surface's limit. */

#include "fuzz.h"
#include "oct/blocks.h"

#include <stdlib.h>
#include <string.h>

#define H "blocks"

int oc_fuzz_blocks(const uint8_t *data, size_t len) {
    const char *js = (const char *)data;
    char err[256];
    static oct_bk_choice ch[64];
    for (int surface = OCT_BK_SURFACE_MESSAGE; surface <= OCT_BK_SURFACE_HOME; surface++)
        for (int strict = 0; strict < 2; strict++) {
            oct_bk_doc d;
            memset(&d, 0, sizeof d);
            err[0] = '\0';
            if (oct_blocks_parse(js, len, surface, strict, &d, err, sizeof err) != 0) {
                if (!err[0]) OC_FUZZ_BROKEN(H, "blocks refused without a reason");
                continue;
            }
            size_t max = surface == OCT_BK_SURFACE_MESSAGE ? OCT_BK_MAX_MESSAGE : OCT_BK_MAX_VIEW;
            if (strict && d.n > max) OC_FUZZ_BROKEN(H, "more blocks accepted than the surface allows");
            free(oct_blocks_text(&d));
            (void)oct_blocks_choices(&d, ch, sizeof ch / sizeof ch[0]);
            oct_blocks_free(&d);
        }
    for (int strict = 0; strict < 2; strict++) {
        oct_bk_view v;
        memset(&v, 0, sizeof v);
        if (oct_blocks_view_parse(js, len, strict, &v, err, sizeof err) == 0) {
            if (v.type != OCT_BK_VIEW_MODAL && v.type != OCT_BK_VIEW_HOME) OC_FUZZ_BROKEN(H, "a view of no kind accepted");
            free(oct_blocks_text(&v.doc));
            oct_blocks_view_free(&v);
        }
    }
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_blocks(data, size); }
