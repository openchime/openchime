/* Tests for segkit, the person mask a camera's background is blurred with
 * (libs/segkit/src/sg/, docs/details/CALLS.md §7):
 *   - segment.bin is the pinned file, and converting the pinned model gives it,
 *     byte for byte, every time; anything else is refused;
 *   - its masks are Google's own runtime's, within 0.02 a pixel and 0.005 on
 *     the mean, on the committed pictures (libs/segkit/tests/test/data,
 *     made by tools/manual/seg_refs.sh);
 *   - thresholded, they overlap the hand-made masks by 0.90 or more;
 *   - the cost, counted: a mask's multiply-adds are the model's, a mask is made
 *     every SG_MASK_EVERY frames, the blur's work a pixel is fixed;
 *   - the blur keeps the person's pixels and changes the room's. */
#include "check.h"
#include "testenv.h"
#include "sg/segkit.h"

#include <math.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The pinned files' SHA-256s. */
#define MODEL_SHA "490e9ea734313e0de10fa0cd9e3c6133e36ea4db2b7a49bde9ef019f72796b8e"
#define PACK_SHA  "6e62a1b1c5ca3a5bb73191c840dee9f79252a10b88d16de920cc7bd8425dd5b3"
/* The model's multiply-adds for one 256 x 144 mask, from its graph's shapes:
 * each convolution's products, each hard-swish, mean, add and multiply's
 * values, and four products a value of each resize (nnkit.h). */
#define MODEL_MACS 36052864ull

static const char *const g_frames[] = { "profile", "portrait", "gesture", "camera", "speaker" };
#define N_FRAMES ((int)(sizeof g_frames / sizeof g_frames[0]))

static void *slurp(const char *rel, size_t *n) {
    char path[4096];
    oc_test_tree_path(rel, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    void *b = len > 0 ? malloc((size_t)len) : NULL;
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *n = b ? (size_t)len : 0;
    return b;
}

static void *frame_file(const char *name, const char *ext, size_t want) {
    char rel[256];
    size_t n;
    snprintf(rel, sizeof rel, "libs/segkit/tests/test/data/%s.%s", name, ext);
    void *b = slurp(rel, &n);
    if (b && n != want) {
        free(b);
        b = NULL;
    }
    if (!b) printf("    %s: missing or not %zu bytes\n", rel, want);
    return b;
}

static int sha_is(const void *p, size_t n, const char *hex) {
    unsigned char h[32];
    char s[65];
    mbedtls_sha256(p, n, h, 0);
    for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", h[i]);
    if (strcmp(s, hex) != 0) printf("    sha256 %s, want %s\n", s, hex);
    return strcmp(s, hex) == 0;
}

/* ---- segment.bin and the converter ------------------------------------------------ */

static void test_pack(void) {
    size_t n;
    uint8_t *tfl = slurp("libs/segkit/tests/test/data/selfie_segmenter_landscape.tflite", &n);
    CHECK(tfl && sha_is(tfl, n, MODEL_SHA));
    CHECK(sha_is(sg_segment_bin, sg_segment_bin_len, PACK_SHA));
    if (!tfl) return;
    uint8_t *a = NULL, *b = NULL;
    size_t al = 0, bl = 0;
    char err[200] = "";
    CHECK(sg_pack_tflite(tfl, n, &a, &al, err, sizeof err) == 0);
    CHECK(sg_pack_tflite(tfl, n, &b, &bl, err, sizeof err) == 0);
    CHECK(a && b && al == bl && memcmp(a, b, al) == 0);
    CHECK(a && al == sg_segment_bin_len && memcmp(a, sg_segment_bin, al) == 0);
    free(a);
    free(b);
    /* refused: not a model; cut short; a layer of another size */
    uint8_t *c = NULL;
    size_t cl;
    CHECK(sg_pack_tflite((const uint8_t *)"not a model at all", 18, &c, &cl, err, sizeof err) == -1 && !c);
    CHECK(sg_pack_tflite(tfl, n / 2, &c, &cl, err, sizeof err) == -1 && !c);
    sg_model *m = sg_model_load(sg_segment_bin, sg_segment_bin_len, err, sizeof err);
    CHECK(m != NULL);
    sg_model_free(m);
    uint8_t *bad = malloc(sg_segment_bin_len);
    memcpy(bad, sg_segment_bin, sg_segment_bin_len);
    bad[16 + 8 * 7 + 1] = 5;                    /* layer 7's window: 5 where it is 3 */
    CHECK(sg_model_load(bad, sg_segment_bin_len, err, sizeof err) == NULL && strstr(err, "layer 7"));
    CHECK(sg_model_load(sg_segment_bin, sg_segment_bin_len - 2, err, sizeof err) == NULL);
    free(bad);
    free(tfl);
    CHECK(sg_model_builtin() != NULL);
}

/* ---- the masks ------------------------------------------------------------------------ */

static void test_reference(void) {
    sg_net *net = sg_net_new(sg_model_builtin());
    static float mask[SG_W * SG_H];
    CHECK(net != NULL);
    for (int i = 0; net && i < N_FRAMES; i++) {
        uint8_t *rgb = frame_file(g_frames[i], "rgb", (size_t)SG_W * SG_H * 3);
        float *ref = frame_file(g_frames[i], "ref", sizeof mask);
        CHECK(rgb && ref);
        if (rgb && ref) {
            sg_mask_rgb(net, rgb, mask, NULL);
            double mx = 0, sum = 0;
            for (int p = 0; p < SG_W * SG_H; p++) {
                double d = fabs((double)mask[p] - ref[p]);
                if (d > mx) mx = d;
                sum += d;
            }
            if (mx > 0.02 || sum / (SG_W * SG_H) > 0.005)
                printf("    %s: max %g mean %g\n", g_frames[i], mx, sum / (SG_W * SG_H));
            CHECK(mx <= 0.02);
            CHECK(sum / (SG_W * SG_H) <= 0.005);
        }
        free(rgb);
        free(ref);
    }
    sg_net_free(net);
}

static void test_hand_masks(void) {
    sg_net *net = sg_net_new(sg_model_builtin());
    static float mask[SG_W * SG_H];
    int good = 0;
    CHECK(net != NULL);
    for (int i = 0; net && i < N_FRAMES; i++) {
        uint8_t *rgb = frame_file(g_frames[i], "rgb", (size_t)SG_W * SG_H * 3);
        uint8_t *hand = frame_file(g_frames[i], "hand", (size_t)SG_W * SG_H);
        CHECK(rgb && hand);
        if (rgb && hand) {
            sg_mask_rgb(net, rgb, mask, NULL);
            int inter = 0, uni = 0;
            for (int p = 0; p < SG_W * SG_H; p++) {
                int a = mask[p] >= 0.5f, b = hand[p] > 127;
                inter += a && b;
                uni += a || b;
            }
            double iou = uni ? (double)inter / uni : 0;
            if (iou < 0.90) printf("    %s: overlap %.4f\n", g_frames[i], iou);
            CHECK(iou >= 0.90);
            good += iou >= 0.90;
        }
        free(rgb);
        free(hand);
    }
    CHECK(good >= 4);
    sg_net_free(net);
}

/* ---- the cost and the blur ---------------------------------------------------------- */

/* The committed picture `name` as an I420 frame of 256 x 144 (BT.601 studio
 * range), into y, u, v. */
static int i420_of(const char *name, uint8_t *y, uint8_t *u, uint8_t *v) {
    uint8_t *rgb = frame_file(name, "rgb", (size_t)SG_W * SG_H * 3);
    if (!rgb) return -1;
    for (int j = 0; j < SG_H; j++)
        for (int i = 0; i < SG_W; i++) {
            const uint8_t *p = rgb + ((size_t)j * SG_W + i) * 3;
            y[j * SG_W + i] = (uint8_t)((66 * p[0] + 129 * p[1] + 25 * p[2] + 128) / 256 + 16);
        }
    for (int j = 0; j < SG_H / 2; j++)
        for (int i = 0; i < SG_W / 2; i++) {
            const uint8_t *p = rgb + ((size_t)(2 * j) * SG_W + 2 * i) * 3;
            u[j * SG_W / 2 + i] = (uint8_t)((-38 * p[0] - 74 * p[1] + 112 * p[2] + 128) / 256 + 128);
            v[j * SG_W / 2 + i] = (uint8_t)((112 * p[0] - 94 * p[1] - 18 * p[2] + 128) / 256 + 128);
        }
    free(rgb);
    return 0;
}

static void test_cost(void) {
    sg_net *net = sg_net_new(sg_model_builtin());
    static float mask[SG_W * SG_H];
    static uint8_t rgb[SG_W * SG_H * 3];
    uint64_t macs = 0;
    CHECK(net != NULL);
    if (!net) return;
    sg_mask_rgb(net, rgb, mask, &macs);
    CHECK(macs == MODEL_MACS);
    sg_net_free(net);
    /* seven frames of 320 x 180, the strength changing at each: masks on the
     * first, the fourth and the seventh, and the same work a pixel whatever it is */
    sg_blur *b = sg_blur_new(sg_model_builtin());
    int w = 320, h = 180, cw = 160, ch = 90;
    uint8_t *y = calloc((size_t)w * h, 1), *u = calloc((size_t)cw * ch, 1), *v = calloc((size_t)cw * ch, 1);
    sg_counts c = { 0 };
    CHECK(b && SG_MASK_EVERY == 3);
    for (int f = 0; b && f < 7; f++) CHECK(sg_blur_i420(b, y, w, u, cw, v, cw, w, h, SG_BLUR_LIGHT + f % 3, &c) == 0);
    CHECK(c.masks == 3);
    CHECK(c.macs == 3 * MODEL_MACS);
    CHECK(c.px_ops == 7ull * SG_BLUR_OPS_PER_PX * ((uint64_t)w * h + 2ull * cw * ch));
    /* a new size makes a new mask at once */
    CHECK(b && sg_blur_i420(b, y, 160, u, 80, v, 80, 160, 90, SG_BLUR_LIGHT, &c) == 0 && c.masks == 4);
    CHECK(b && sg_blur_i420(b, y, 1, u, 1, v, 1, 1, 1, SG_BLUR_LIGHT, &c) == -1);
    CHECK(b && sg_blur_i420(b, y, 160, u, 80, v, 80, 160, 90, 0, &c) == -1);
    CHECK(b && sg_blur_i420(b, y, 160, u, 80, v, 80, 160, 90, SG_BLUR_HEAVY + 1, &c) == -1);
    sg_blur_free(b);
    free(y);
    free(u);
    free(v);
}

/* At each strength: at the model's own size the mask lies on luma pixel for
 * pixel, so wholly person is the pixel as it was, and wholly room is the
 * blur's. What is left of the room's sharpness, the squared difference between
 * one pixel and the next (squared, since an edge smeared over more pixels adds
 * up to the same), falls by a quarter or more at every step up. */
static void test_blur_strengths(void) {
    static uint8_t y0[SG_W * SG_H], u0[SG_W * SG_H / 4], v0[SG_W * SG_H / 4];
    static uint8_t y[SG_W * SG_H], u[SG_W * SG_H / 4], v[SG_W * SG_H / 4];
    CHECK(i420_of("camera", y0, u0, v0) == 0);
    sg_blur *b = sg_blur_new(sg_model_builtin());
    CHECK(b != NULL);
    double before = 0;
    for (int s = 0; b && s <= SG_BLUR_HEAVY; s++) {
        memcpy(y, y0, sizeof y);
        memcpy(u, u0, sizeof u);
        memcpy(v, v0, sizeof v);
        CHECK(sg_blur_i420(b, y, SG_W, u, SG_W / 2, v, SG_W / 2, SG_W, SG_H, s ? s : SG_BLUR_LIGHT, NULL) == 0);
        const uint8_t *p = s ? y : y0;      /* first the picture itself */
        const float *m = sg_blur_mask(b);
        long person = 0, kept = 0, room = 0;
        double moved = 0, detail = 0;
        for (int i = 0; m && i < SG_W * SG_H; i++) {
            int a = (int)(m[i] * 255.0f + 0.5f);
            if (a == 255) {
                person++;
                kept += p[i] == y0[i];
            } else if (a == 0 && i % SG_W && (int)(m[i - 1] * 255.0f + 0.5f) == 0) {
                room++;
                moved += abs(p[i] - y0[i]);
                detail += (p[i] - p[i - 1]) * (p[i] - p[i - 1]);
            }
        }
        CHECK(person > 1000 && kept == person);
        CHECK(room > 1000);
        if (s) CHECK(moved / room >= 2.0 && detail <= 0.75 * before);
        before = detail;
    }
    sg_blur_free(b);
}

int run_segkit_tests(void) {
    printf("test_segkit: the person mask and the background blur\n");
    test_pack();
    test_reference();
    test_hand_masks();
    test_cost();
    test_blur_strengths();
    return failures;
}
