/* The reference masks segkit is held to (docs/details/VENDORS.md, segkit.h):
 * each test picture's mask as Google's own runtime computes it, MediaPipe's
 * image segmenter from its C library (libmediapipe.so, as the mediapipe wheel
 * ships it), on the same model file seg_pack converts. Run once, by
 * tools/manual/seg_refs.sh, inside a throwaway container; its outputs are
 * committed and no test runs it.
 *
 * Each picture is 256 x 144 RGB bytes, the model's own input size, so the
 * segmenter's resizing is the identity and the mask is the network's output.
 *
 * Usage: seg_refs <libmediapipe.so> <model.tflite> <in.rgb> <out.f32> [<in.rgb> <out.f32> ...]
 * Built by tools/manual/seg_refs.sh. */
#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define W 256
#define H 144

/* The C API's structures, as mediapipe/tasks/c declares them. */
typedef struct {
    const char *model_asset_buffer;
    unsigned int model_asset_buffer_count;
    const char *model_asset_path;
    int file_descriptor;
    int delegate;                 /* 1: CPU */
    int host_environment, host_system;
    const char *host_version, *ca_bundle_path, *app_id, *app_version, *npu_dispatch_library_dir;
    int cpu_num_threads;
    bool cpu_use_xnnpack;
    const char *gpu_cached_kernel_path, *gpu_serialized_model_dir, *gpu_model_token;
    int gpu_backend;
    size_t litert_runtime_handle, litert_gpu_accelerator_handle;
    void *litert_runtime_context;
} mp_base_options;

typedef struct {
    mp_base_options base_options;
    int running_mode;             /* 1: IMAGE */
    const char *display_names_locale;
    bool output_confidence_masks, output_category_mask;
    void *result_callback, *result_callback_user_data;
} mp_segmenter_options;

typedef struct {
    void **confidence_masks;
    uint32_t confidence_masks_count;
    void *category_mask;
    uint32_t has_category_mask;
    float *quality_scores;
    uint32_t quality_scores_count;
} mp_segmenter_result;

typedef int (*create_fn)(const mp_segmenter_options *, void **, char **);
typedef int (*segment_fn)(void *, void *, const void *, mp_segmenter_result *, char **);
typedef void (*close_result_fn)(mp_segmenter_result *);
typedef int (*close_fn)(void *, char **);
typedef int (*image_fn)(int, int, int, const uint8_t *, int, void **, char **);
typedef int (*data_f32_fn)(void *, const float **, char **);
typedef int (*dim_fn)(void *);
typedef void (*image_free_fn)(void *);

static void *sym(void *lib, const char *name) {
    void *p = dlsym(lib, name);
    if (!p) {
        fprintf(stderr, "libmediapipe has no %s\n", name);
        exit(1);
    }
    return p;
}

int main(int argc, char **argv) {
    if (argc < 5 || (argc - 3) % 2) {
        fprintf(stderr, "usage: seg_refs <libmediapipe.so> <model.tflite> <in.rgb> <out.f32> ...\n");
        return 2;
    }
    void *lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    create_fn create = (create_fn)sym(lib, "MpImageSegmenterCreate");
    segment_fn segment = (segment_fn)sym(lib, "MpImageSegmenterSegmentImage");
    close_result_fn close_result = (close_result_fn)sym(lib, "MpImageSegmenterCloseResult");
    close_fn seg_close = (close_fn)sym(lib, "MpImageSegmenterClose");
    image_fn image = (image_fn)sym(lib, "MpImageCreateFromUint8Data");
    data_f32_fn data_f32 = (data_f32_fn)sym(lib, "MpImageDataFloat32");
    dim_fn width = (dim_fn)sym(lib, "MpImageGetWidth"), height = (dim_fn)sym(lib, "MpImageGetHeight");
    image_free_fn image_free = (image_free_fn)sym(lib, "MpImageFree");

    mp_segmenter_options o = { 0 };
    o.base_options.model_asset_path = argv[2];
    o.base_options.delegate = 1;
    o.running_mode = 1;
    o.display_names_locale = "en";
    o.output_confidence_masks = true;
    void *seg = NULL;
    char *err = NULL;
    if (create(&o, &seg, &err) != 0) {
        fprintf(stderr, "segmenter: %s\n", err ? err : "failed");
        return 1;
    }
    static uint8_t rgb[W * H * 3];
    for (int i = 3; i + 1 < argc; i += 2) {
        FILE *f = fopen(argv[i], "rb");
        if (!f || fread(rgb, 1, sizeof rgb, f) != sizeof rgb) {
            fprintf(stderr, "%s: not %d bytes\n", argv[i], (int)sizeof rgb);
            return 1;
        }
        fclose(f);
        void *img = NULL;
        mp_segmenter_result r = { 0 };
        const float *m = NULL;
        if (image(1 /* SRGB */, W, H, rgb, (int)sizeof rgb, &img, &err) != 0 || segment(seg, img, NULL, &r, &err) != 0 ||
            r.confidence_masks_count < 1 || width(r.confidence_masks[0]) != W || height(r.confidence_masks[0]) != H ||
            data_f32(r.confidence_masks[0], &m, &err) != 0) {
            fprintf(stderr, "%s: %s\n", argv[i], err ? err : "no 256 x 144 confidence mask");
            return 1;
        }
        FILE *out = fopen(argv[i + 1], "wb");
        if (!out || fwrite(m, sizeof *m, W * H, out) != W * H || fclose(out) != 0) {
            perror(argv[i + 1]);
            return 1;
        }
        close_result(&r);
        image_free(img);
        printf("%s -> %s\n", argv[i], argv[i + 1]);
    }
    seg_close(seg, &err);
    return 0;
}
