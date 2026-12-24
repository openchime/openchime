/* Harness: Block Kit (oct_blocks_parse, oct_blocks_view_parse), as the daemon
 * reads an app's blocks and the clients read what it stored: strict and not,
 * on each surface, and each block's text form and choices from what was read;
 * every element inside others found by its count; a data table's view and a
 * chart's geometry; blocks as they are read back. None crashes; one accepted
 * keeps to its surface's limit, counting blocks inside others. */

#include "fuzz.h"
#include "oct/bkview.h"
#include "oct/blocks.h"

#include <stdlib.h>
#include <string.h>

#define H "blocks"

static size_t all_blocks(const oct_bk_block *b) {
    size_t n = 1;
    for (size_t i = 0; i < b->n_kids; i++) n += all_blocks(&b->kids[i]);
    return n;
}

/* A block and those inside it: its view and geometry, which must stay in its box. */
static void views(const oct_bk_block *b) {
    static size_t rows[256];
    size_t m = 0, pages = 0;
    if (b->type == OCT_BK_DATA_TABLE)
        for (int col = -1; col < (int)b->cols && col < 4; col++) {
            size_t n = oct_bk_table_view(b, col == 0 ? "a" : NULL, col, col & 1, 0, rows, 256, &m, &pages);
            for (size_t i = 0; i < n; i++) if (rows[i] == 0 || rows[i] >= b->rows) OC_FUZZ_BROKEN(H, "a table's view gave a row it does not have");
        }
    if (b->chart) {
        oct_bk_box box = { 0, 0, 100, 100 };
        oct_bk_box bar;
        float x, y;
        double st[16], sw[16];
        for (size_t s = 0; s < b->chart->n_series; s++)
            for (size_t k = 0; k < b->chart->n_cats; k++) {
                if (oct_bk_chart_bar(b->chart, s, k, box, &bar) == 0 && (bar.x < -0.01f || bar.x + bar.w > 100.01f)) OC_FUZZ_BROKEN(H, "a bar outside its box");
                if (oct_bk_chart_point(b->chart, s, k, box, &x, &y) == 0 && (x < 0 || x > 100)) OC_FUZZ_BROKEN(H, "a point outside its box");
            }
        (void)oct_bk_pie_slices(b->chart, st, sw, 16);
    }
    for (size_t i = 0; i < b->n_kids; i++) views(&b->kids[i]);
}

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
            size_t max = surface == OCT_BK_SURFACE_MESSAGE ? OCT_BK_MAX_MESSAGE : OCT_BK_MAX_VIEW, all = 0;
            for (size_t i = 0; i < d.n; i++) all += all_blocks(&d.b[i]);
            if (strict && all > max) OC_FUZZ_BROKEN(H, "more blocks accepted than the surface allows");
            for (size_t i = 0; i < d.n; i++) {
                size_t n = oct_blocks_n_els(&d.b[i]);
                for (size_t k = 0; k < n; k++) {
                    const oct_bk_block *h = NULL;
                    if (d.b[i].n_kids && !oct_blocks_el_at(&d, i, (int)k, &h)) OC_FUZZ_BROKEN(H, "an element counted but not found");
                }
                views(&d.b[i]);
            }
            free(oct_blocks_text(&d));
            (void)oct_blocks_choices(&d, ch, sizeof ch / sizeof ch[0]);
            oct_blocks_free(&d);
        }
    free(oct_blocks_read_back(js, len));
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
