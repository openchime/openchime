/* Tests for the camera's background blur in the call engine (docs/details/CALLS.md §7.9):
 * a picture with a known person in it (tests/test/data/camera_blur.rgb, a
 * photograph from Open Images, CC BY 2.0, with its hand-made person mask,
 * camera_blur.hand) captured at twice the size it is sent, through the camera
 * loop's own step for a frame (occ_call_engine_camera_seam_frame). Off: what
 * the encoder is given is the frame fitted to the size sent, and the preview
 * the frame as captured, as before. On, at each strength: the room behind the person changes and
 * the person does not, at the size sent, and the preview is that frame. */
#include "check.h"
#include "testenv.h"
#include "occ/engine.h"
#include "ocv/media.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 256      /* the picture's size, and the size it is sent at */
#define H 144

static void *slurp(const char *rel, size_t want) {
    char path[4096];
    oc_test_tree_path(rel, path, sizeof path);
    FILE *f = fopen(path, "rb");
    void *b = f ? malloc(want) : NULL;
    if (b && fread(b, 1, want, f) != want) {
        free(b);
        b = NULL;
    }
    if (f) fclose(f);
    if (!b) printf("    %s: missing or short\n", rel);
    return b;
}

/* The picture, BT.601 studio range, captured at 2W x 2H (each pixel four). */
static int captured(ocm_frame *f) {
    uint8_t *rgb = slurp("tests/test/data/camera_blur.rgb", (size_t)W * H * 3);
    if (!rgb || ocv_frame_alloc(f, 2 * W, 2 * H) != 0) {
        free(rgb);
        return -1;
    }
    for (int y = 0; y < 2 * H; y++)
        for (int x = 0; x < 2 * W; x++) {
            const uint8_t *p = rgb + ((size_t)(y / 2) * W + x / 2) * 3;
            f->plane[0][y * f->stride[0] + x] = (uint8_t)((66 * p[0] + 129 * p[1] + 25 * p[2] + 128) / 256 + 16);
        }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const uint8_t *p = rgb + ((size_t)y * W + x) * 3;
            f->plane[1][y * f->stride[1] + x] = (uint8_t)((-38 * p[0] - 74 * p[1] + 112 * p[2] + 128) / 256 + 128);
            f->plane[2][y * f->stride[2] + x] = (uint8_t)((112 * p[0] - 94 * p[1] - 18 * p[2] + 128) / 256 + 128);
        }
    f->pts_us = 1000;
    free(rgb);
    return 0;
}

static int same_frame(const ocm_frame *a, const ocm_frame *b) {
    if (a->width != b->width || a->height != b->height) return 0;
    for (int p = 0; p < 3; p++) {
        int w = p ? a->width / 2 : a->width, h = p ? a->height / 2 : a->height;
        for (int y = 0; y < h; y++)
            if (memcmp(a->plane[p] + y * a->stride[p], b->plane[p] + y * b->stride[p], (size_t)w) != 0) return 0;
    }
    return 1;
}

/* The hand-made mask shrunk away from its edge by `r` pixels: inside (1) where
 * every pixel within r is person, outside (0) where every one is room, else -1. */
static void eroded(const uint8_t *hand, int r, int8_t *out) {
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int any_p = 0, any_r = 0;
            for (int dy = -r; dy <= r; dy++)
                for (int dx = -r; dx <= r; dx++) {
                    int yy = y + dy, xx = x + dx;
                    if (yy < 0 || yy >= H || xx < 0 || xx >= W) continue;
                    if (hand[yy * W + xx] > 127) any_p = 1;
                    else any_r = 1;
                }
            out[y * W + x] = any_p && !any_r ? 1 : any_r && !any_p ? 0 : -1;
        }
}

static void test_camera_blur(void) {
    occ_call_engine_opts o;
    memset(&o, 0, sizeof o);
    occ_call_engine *e = occ_call_engine_new(&o);
    ocm_frame f = { 0 }, fit = { 0 }, out = { 0 }, view = { 0 };
    uint8_t *hand = slurp("tests/test/data/camera_blur.hand", (size_t)W * H);
    CHECK(e && hand && captured(&f) == 0);
    if (!e || !hand || !f.width) goto done;
    CHECK(ocv_frame_alloc(&fit, W, H) == 0);
    ocv_i420_fit(&f, &fit);
    uint32_t seq = 0;

    /* Off: fitted, nothing else; the preview the frame as captured. */
    CHECK(occ_call_engine_camera_seam_frame(e, &f, W, H, &out) == 0);
    CHECK(same_frame(&out, &fit));
    CHECK(occ_call_engine_camera_frame(e, 0, &view, &seq) == 1 && same_frame(&view, &f));

    /* On, at each strength in turn, from the next frame: the room changes, more
     * at each step up, the person does not; the preview is what is sent. */
    static int8_t where[W * H];
    eroded(hand, 4, where);
    long last = 0;
    for (int s = OCC_BLUR_LIGHT; s <= OCC_BLUR_HEAVY; s++) {
        occ_call_engine_camera_blur(e, s);
        CHECK(occ_call_engine_camera_seam_frame(e, &f, W, H, &out) == 0);
        CHECK(occ_call_engine_camera_frame(e, 0, &view, &seq) == 1 && same_frame(&view, &out));
        long person = 0, kept = 0, room = 0, moved = 0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int a = out.plane[0][y * out.stride[0] + x], b = fit.plane[0][y * fit.stride[0] + x];
                if (where[y * W + x] == 1) {
                    person++;
                    kept += a == b;
                } else if (where[y * W + x] == 0) {
                    room++;
                    moved += abs(a - b);
                }
            }
        if (person && kept * 100 < person * 99) printf("    strength %d: %ld of %ld of the person kept\n", s, kept, person);
        CHECK(person > 2000 && kept * 100 >= person * 99);
        CHECK(room > 2000 && moved >= 2 * room && moved > last);
        last = moved;
    }

    /* A strength there is not: off. */
    occ_call_engine_camera_blur(e, OCC_BLUR_COUNT);
    CHECK(occ_call_engine_camera_seam_frame(e, &f, W, H, &out) == 0 && same_frame(&out, &fit));

    /* Off again: as before. */
    occ_call_engine_camera_blur(e, OCC_BLUR_OFF);
    CHECK(occ_call_engine_camera_seam_frame(e, &f, W, H, &out) == 0);
    CHECK(same_frame(&out, &fit));
done:
    ocv_frame_free(&f);
    ocv_frame_free(&fit);
    ocv_frame_free(&out);
    ocv_frame_free(&view);
    free(hand);
    occ_call_engine_free(e);
}

int run_camera_blur_tests(void) {
    printf("test_camera_blur: a camera frame through the engine's step, blur off and at each strength\n");
    test_camera_blur();
    return failures;
}
