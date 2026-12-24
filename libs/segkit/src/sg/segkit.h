/*
 * OpenChime — segkit: the person in a camera picture, told from the room behind
 * them, in plain C (docs/details/CALLS.md §7.9).
 *
 * Runs Google's MediaPipe Selfie Segmentation model (its landscape variant,
 * 256 x 144) on nnkit's kernels: one thread, no intrinsics, no inference
 * library. The model is segment.bin, made from the published .tflite by
 * sg_pack_tflite (tools/manual/seg_pack.c runs it) and compiled into the
 * client. On it, segkit blurs everything in an I420 frame but the person.
 */
#ifndef SG_SEGKIT_H
#define SG_SEGKIT_H

#include <stddef.h>
#include <stdint.h>

#define SG_W 256                   /* the model's input and mask, in pixels */
#define SG_H 144
#define SG_LAYERS 55               /* its convolutions, in the order it runs them */
/* A mask is computed on every SG_MASK_EVERY-th frame and kept for those in
 * between, so the network's cost a second is a third of the camera's frame
 * rate's (docs/details/CALLS.md §7.9). */
#define SG_MASK_EVERY 3

/* ---- segment.bin ----------------------------------------------------------------
 *
 * header (16 bytes)   magic "OCSEGMT1", u32 layer count (SG_LAYERS), u32 the
 *                     number of float16 values that follow the records
 * records             SG_LAYERS x { u8 kind (0 convolution, 1 depthwise, 2
 *                     transposed), u8 kh, u8 kw, u8 stride, u16 cin, u16 cout },
 *                     all little-endian, in the order the network runs them
 * values              per layer, its weights then its cout biases: the model's
 *                     own IEEE half-precision values, unchanged, little-endian,
 *                     the weights reordered from the model's [cout][kh][kw][cin]
 *                     to [kh][kw][cin][cout] (a depthwise layer's [kh][kw][c],
 *                     cin = cout = c, as the model has it)
 *
 * Every layer has to be the one the network expects (kind, size, stride,
 * channels), or the file is refused. */
#define SG_MAGIC "OCSEGMT1"

enum { SG_CONV = 0, SG_DEPTHWISE = 1, SG_TRANSPOSED = 2 };

/* The model, made ready from segment.bin's bytes: its weights in float, laid
 * out for nnkit. Read-only once loaded, so masks may be made with it on any
 * number of threads, each with an sg_net of its own. */
typedef struct sg_model sg_model;

/* NULL with the reason in `err` when the bytes are not a segment.bin this
 * segkit runs. */
sg_model *sg_model_load(const uint8_t *pack, size_t len, char *err, size_t errcap);
/* The model compiled into the program (libs/segkit/data/segment.bin), loaded
 * once on first use and kept; NULL when that failed. Thread-safe. */
const sg_model *sg_model_builtin(void);
void sg_model_free(sg_model *m);

/* The compiled-in segment.bin's bytes. */
extern const unsigned char sg_segment_bin[];
extern const size_t sg_segment_bin_len;

/* ---- one mask ------------------------------------------------------------------- */

typedef struct sg_net sg_net;
sg_net *sg_net_new(const sg_model *m);
void    sg_net_free(sg_net *n);

/* The mask of a 256 x 144 picture, rgb's pixels R, G, B bytes in rows: mask
 * holds SG_W * SG_H values from 0 (the room) to 1 (the person), in rows. Adds
 * the multiply-adds it did to *macs (NULL: not counted). */
void sg_mask_rgb(sg_net *n, const uint8_t *rgb, float *mask, uint64_t *macs);
/* The same from the network's own input: SG_W * SG_H * 3 floats, R, G, B a
 * pixel, each from 0 to 1. */
void sg_mask(sg_net *n, const float *in, float *mask, uint64_t *macs);

/* ---- the blur ---------------------------------------------------------------------
 *
 * A camera frame in I420 (a luma plane, two chroma planes half its width and
 * height) is blurred where the mask says room and kept where it says person:
 * each plane is box-blurred twice across and twice down (a running sum, so
 * the same work a pixel whatever the radius), the mask is resized to the plane
 * (bilinear, half-pixel centres) and each pixel is the mask's mix of the two. */
typedef struct {
    uint64_t macs;      /* the network's multiply-adds (sg_mask) */
    uint64_t masks;     /* masks computed */
    uint64_t px_ops;    /* the blur's and blend's operations */
} sg_counts;

/* The blur's operations a pixel of each plane: 4 passes of an add, a subtract
 * and a scale, then the mask's four products and the mix's two. */
#define SG_BLUR_OPS_PER_PX (4 * 3 + 4 + 2)

/* How strong the blur is: the box's radius on luma, a share of the frame's
 * width (at least 1; half as much on chroma). */
enum { SG_BLUR_LIGHT = 1,    /* 1/80: softened */
       SG_BLUR_MEDIUM = 2,   /* 1/40: shapes and colours */
       SG_BLUR_HEAVY = 3 };  /* 1/20: a wash of colour */

typedef struct sg_blur sg_blur;
/* NULL when the model is NULL or memory ran out. */
sg_blur *sg_blur_new(const sg_model *m);
void     sg_blur_free(sg_blur *b);
/* Blur the background of one frame in place, at `strength`, an SG_BLUR_* (it may
 * change from one frame to the next). A new mask is computed on the
 * first frame, on every SG_MASK_EVERY-th after it and whenever the frame's size
 * changes; the last one is used in between. Adds what it did to *c (may be
 * NULL). 0, or -1 when a plane is too small (w or h under 2), the strength is
 * none of them or memory ran out, the frame then left as it was. */
int sg_blur_i420(sg_blur *b, uint8_t *y, int ys, uint8_t *u, int us, uint8_t *v, int vs, int w, int h,
                 int strength, sg_counts *c);
/* The mask the last frame used (SG_W * SG_H floats), or NULL before the first. */
const float *sg_blur_mask(const sg_blur *b);

/* ---- the converter ---------------------------------------------------------------
 *
 * segment.bin from the published model: selfie_segmenter_landscape.tflite,
 * read with no library (a bounds-checked FlatBuffers reader). It takes the
 * float16 weights and biases of every convolution in the order the graph runs
 * them, and refuses anything that is not exactly that model: another sequence
 * of operators, a convolution of another shape, stride, padding or dilation, an
 * activation fused where the network has none, a resize that is not
 * half-pixel, weights that are not float16. The same file gives the same bytes.
 * 0 with *out (malloc'd) and *outlen; -1 with the reason in `err`. */
int sg_pack_tflite(const uint8_t *tfl, size_t len, uint8_t **out, size_t *outlen, char *err, size_t errcap);

#endif
