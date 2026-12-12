/*
 * JPEG (ISO 32000-2 §7.4.8), through libjpeg-turbo, with its slower and exact inverse
 * transform: the same bytes on every machine. A CMYK picture comes out as it is stored;
 * Adobe's are the other way up, which `info` says.
 */
#include "pk/pdfkit.priv.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include <jpeglib.h>

/* The one library here that reports by jumping: caught where it was called. */
typedef struct { struct jpeg_error_mgr m; jmp_buf back; } errs;
static void failed(j_common_ptr c) { longjmp(((errs *)c->err)->back, 1); }
static void quiet(j_common_ptr c, int level) { (void)c; (void)level; }
static void no_text(j_common_ptr c) { (void)c; }

int pk_dct(pk_context *c, const uint8_t *in, size_t n, int transform, pk_buf *out, pk_imginfo *info) {
    struct jpeg_decompress_struct j;
    errs e;
    uint8_t *volatile row = NULL;
    volatile int got = 0;
    memset(&j, 0, sizeof j);
    j.err = jpeg_std_error(&e.m);
    e.m.error_exit = failed;
    e.m.emit_message = quiet;
    e.m.output_message = no_text;
    if (setjmp(e.back)) { jpeg_destroy_decompress(&j); pk_free(c, row); return got ? 0 : -1; }
    jpeg_create_decompress(&j);
    j.mem->max_memory_to_use = (long)(c->lim.max_bytes < (size_t)1 << 30 ? c->lim.max_bytes : (size_t)1 << 30);
    jpeg_mem_src(&j, in, n);
    if (jpeg_read_header(&j, TRUE) != JPEG_HEADER_OK) { jpeg_destroy_decompress(&j); return -1; }
    if ((size_t)j.image_width * j.image_height > c->lim.max_pixels || (size_t)j.image_width * j.image_height * (size_t)j.num_components > c->lim.max_bytes) {
        pk_fail(c, PK_E_MEMORY);
        jpeg_destroy_decompress(&j);
        return -1;
    }
    /* Adobe's marker says how it was made; without one, the dictionary may, and else a
     * picture of three parts was turned. */
    if (j.num_components == 3) {
        int turned = j.saw_Adobe_marker ? j.Adobe_transform != 0 : transform >= 0 ? transform != 0 : !(j.comp_info[0].component_id == 'R' && j.comp_info[1].component_id == 'G');
        j.jpeg_color_space = turned ? JCS_YCbCr : JCS_RGB;
        j.out_color_space = JCS_RGB;
    } else if (j.num_components == 4) {
        int turned = j.saw_Adobe_marker ? j.Adobe_transform == 2 : transform > 0;
        j.jpeg_color_space = turned ? JCS_YCCK : JCS_CMYK;
        j.out_color_space = JCS_CMYK;
    } else if (j.num_components == 1) j.out_color_space = JCS_GRAYSCALE;
    j.dct_method = JDCT_ISLOW;
    j.do_fancy_upsampling = TRUE;
    jpeg_start_decompress(&j);
    size_t w = (size_t)j.output_width * (size_t)j.output_components;
    if (info) { info->w = (int)j.output_width; info->h = (int)j.output_height; info->n = j.output_components; info->bpc = 8; info->cmyk_inverted = 0; }
    if (!(row = pk_malloc(c, w ? w : 1))) { jpeg_destroy_decompress(&j); return -1; }
    while (j.output_scanline < j.output_height) {
        JSAMPROW r = row;
        if (jpeg_read_scanlines(&j, &r, 1) != 1 || pk_buf_add(c, out, row, w) != 0 || !pk_ok(c)) break;
        got = 1;
    }
    jpeg_destroy_decompress(&j);
    pk_free(c, row);
    return 0;
}
