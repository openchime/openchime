/*
 * Image previews (ARCH-137, docs/details/IMAGE-PREVIEWS.md).
 *
 * The daemon makes two smaller copies of an uploaded JPEG, PNG or WebP --
 * the inline rung, which a message shows in the timeline, and the expanded
 * rung, which the image viewer shows -- once, at upload, so a reader never
 * downloads a multi-megabyte original to see a thumbnail. A PDF's are of its first
 * page, and ocd_preview_page draws any one. Each copy keeps its
 * original's format, a page being a PNG: a screenshot stays lossless, a photo stays lossy.
 *
 * This is the first place the daemon parses untrusted media, so every decode
 * is bounded four ways and none of the bounds can be turned off. None is a
 * time: the same file is refused, or is not, on every machine:
 *
 *   - only the hardened decoders: libjpeg-turbo, libspng, libwebp, and pdfkit,
 *     held besides to OCD_PREVIEW_PDF_BYTES of memory;
 *   - a byte cap: an input larger than `max_bytes` is not decoded;
 *   - a pixel cap: the dimensions are read from the header and checked
 *     against `max_pixels` BEFORE any pixel buffer is allocated, which is what
 *     stops a decompression bomb;
 *   - a bound on the work a small file can ask for: a progressive JPEG's
 *     scans are counted, and so are the steps drawing a PDF's page takes
 *     (`max_work`). What everything else takes is its pixels', which were.
 *
 * An image refused by any of them, or one that does not decode, simply gets
 * no preview: the original is served, and nobody is told of an error.
 *
 * Pure: no I/O, no globals, no threads. The transfer workers call it
 * (libs/openchimed/src/ocd/xferpool.c, OCD_XFER_PREVIEW), never the network loop.
 */
#ifndef OCD_PREVIEW_H
#define OCD_PREVIEW_H

#include <stddef.h>
#include <stdint.h>

#include "ocw/protocol.h"   /* OCW_PREVIEW_MAX_*: the bounds the clients hold to as well */

/* The two rungs. Their numbers are the wire's (PROTOCOL.md, PREVIEW_BEGIN). */
#define OCD_PREVIEW_RUNG_INLINE   1
#define OCD_PREVIEW_RUNG_EXPANDED 2
#define OCD_PREVIEW_RUNGS         2

/* Defaults for the settings (CONFIG.md, "Attachments"). */
#define OCD_PREVIEW_INLINE_DEFAULT      480u          /* px, the longer side   */
#define OCD_PREVIEW_EXPANDED_DEFAULT    1600u         /* px, the longer side   */
#define OCD_PREVIEW_MAX_BYTES_DEFAULT   OCW_PREVIEW_MAX_BYTES
#define OCD_PREVIEW_MAX_PIXELS_DEFAULT  OCW_PREVIEW_MAX_PIXELS
/* An image no larger than the inline box on both sides and no larger than
 * this many bytes gets no preview: the original is as cheap to send. */
#define OCD_PREVIEW_SMALL_BYTES         (256u << 10)
/* What drawing a PDF's page may hold at once. */
#define OCD_PREVIEW_PDF_BYTES           (192u << 20)
/* And the steps it may take (pdfkit.h, max_work): over a hundred times the half
 * million that the heaviest pages of the documents it was measured on take. */
#define OCD_PREVIEW_PDF_WORK            64000000u

typedef struct {
    uint32_t inline_px;     /* longer side of the inline rung's box            */
    uint32_t expanded_px;   /* longer side of the expanded rung's box          */
    uint64_t max_bytes;     /* the byte cap on the input                        */
    uint64_t max_pixels;    /* the pixel cap, width x height, from the header   */
    uint64_t max_work;      /* the steps drawing a PDF's page may take          */
    uint64_t pdf_bytes;     /* the memory drawing a PDF's page may hold; 0: OCD_PREVIEW_PDF_BYTES */
    /* Asked while a PDF's page is drawn: not 0 when nobody wants it any more,
     * and it ends there with OCD_PREVIEW_STOPPED. NULL: never. */
    int      (*stop)(void *ctx);
    void      *stop_ctx;
    /* Noto Sans CJK, for a PDF whose Chinese, Japanese or Korean font is not in it;
     * NULL and that text is left out. Borrowed. */
    const uint8_t *cjk;
    size_t         cjk_len;
} ocd_preview_limits;

typedef enum {
    OCD_IMG_UNKNOWN = 0,
    OCD_IMG_JPEG,
    OCD_IMG_PNG,
    OCD_IMG_WEBP,
    OCD_IMG_GIF,
    OCD_IMG_HEIC,
    OCD_IMG_PDF,
} ocd_img_format;

typedef enum {
    OCD_PREVIEW_MADE = 0,     /* both rungs made                                  */
    OCD_PREVIEW_SMALL,        /* fits the inline box and is small: none needed    */
    OCD_PREVIEW_PASSTHROUGH,  /* GIF, HEIC, an animated PNG or WebP, or another
                              * type: never previewed, the original is served    */
    OCD_PREVIEW_TOO_BIG,      /* over the byte cap                                */
    OCD_PREVIEW_TOO_MANY_PX,  /* over the pixel cap, read from the header         */
    OCD_PREVIEW_TOO_COMPLEX,  /* more scans, or more steps to draw, than allowed  */
    OCD_PREVIEW_STOPPED,      /* `stop` said so                                   */
    OCD_PREVIEW_MALFORMED,    /* did not decode, or an unsupported variant         */
    OCD_PREVIEW_NO_MEMORY,
} ocd_preview_status;

typedef struct {
    uint8_t    *data;        /* the encoded preview (heap)                        */
    size_t      len;
    uint32_t    width, height;
    const char *mime;        /* static: image/jpeg, image/png or image/webp      */
} ocd_preview_rung;

typedef struct {
    ocd_preview_status status;
    ocd_img_format     format;
    uint32_t          width, height;    /* the original's, when the header gave them */
    ocd_preview_rung   rung[OCD_PREVIEW_RUNGS];   /* [0] inline, [1] expanded          */
} ocd_preview_set;

/* The limits with every field at its default. */
void ocd_preview_limits_default(ocd_preview_limits *l);

/* The format by the file's own magic bytes; the uploader's MIME type is not
 * trusted for this. */
ocd_img_format ocd_preview_sniff(const uint8_t *buf, size_t len);

/* The dimensions from the header alone, allocating no pixels. 0 when they
 * were read, -1 when the header does not parse (or the format has none this
 * reads: GIF, HEIC). */
int ocd_preview_probe(const uint8_t *buf, size_t len, uint32_t *w, uint32_t *h);

/* Make the previews of `buf`. Always fills `out` (status, and the original's
 * format and dimensions where known); on OCD_PREVIEW_MADE both rungs hold an
 * encoded image the caller frees with ocd_preview_set_free. Returns
 * out->status. A NULL `lim` is the defaults. */
ocd_preview_status ocd_preview_make(const uint8_t *buf, size_t len, const ocd_preview_limits *lim,
                                  ocd_preview_set *out);

/* Page `page` (0 the first) of the PDF in `buf`, as a PNG whose longer side is the
 * expanded rung's, and how many there are: OCD_PREVIEW_MADE and `out` the caller's
 * to free (out->data), or why not. `*pages` is said whenever the file was read.
 * OCD_PREVIEW_MALFORMED for no such page, a damaged file or one that needs a
 * password; OCD_PREVIEW_PASSTHROUGH for what is not a PDF. */
ocd_preview_status ocd_preview_page(const uint8_t *buf, size_t len, const ocd_preview_limits *lim, uint32_t page,
                                  ocd_preview_rung *out, uint32_t *pages);

void ocd_preview_set_free(ocd_preview_set *s);

/* The fitted size: (w, h) scaled down, aspect kept, so the longer side is at
 * most `box`; never scaled up, never below 1. */
void ocd_preview_fit(uint32_t w, uint32_t h, uint32_t box, uint32_t *ow, uint32_t *oh);

/* The status as a word for the log. */
const char *ocd_preview_status_name(ocd_preview_status s);

#endif /* OCD_PREVIEW_H */
