/* segment.bin from the published model (docs/details/VENDORS.md, segkit.h):
 * reads selfie_segmenter_landscape.tflite as Google publishes it and writes
 * the float16 weights of its 55 layers in the order segkit runs them, through
 * sg_pack_tflite, which refuses any other model. The same file gives the same
 * bytes; libs/segkit/data/segment.bin is its output, committed.
 *
 * Usage: seg_pack <model.tflite> <segment.bin>
 * Built by `make build/manual/seg_pack`. */
#include "sg/segkit.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: seg_pack <model.tflite> <segment.bin>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 1;
    }
    uint8_t *in = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : 1 << 20;
            uint8_t *p = realloc(in, cap);
            if (!p) { fprintf(stderr, "out of memory\n"); return 1; }
            in = p;
        }
        size_t r = fread(in + n, 1, cap - n, f);
        if (!r) break;
        n += r;
    }
    fclose(f);
    uint8_t *out;
    size_t len;
    char err[200];
    if (sg_pack_tflite(in, n, &out, &len, err, sizeof err) != 0) {
        fprintf(stderr, "%s: %s\n", argv[1], err);
        return 1;
    }
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp", argv[2]);
    FILE *o = fopen(tmp, "wb");
    if (!o || fwrite(out, 1, len, o) != len || fclose(o) != 0 || rename(tmp, argv[2]) != 0) {
        perror(argv[2]);
        return 1;
    }
    printf("%s: %zu bytes\n", argv[2], len);
    free(in);
    free(out);
    return 0;
}
