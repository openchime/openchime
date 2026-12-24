/*
 * pdfkit: a PDF renderer (docs/details/PDFKIT.md). A document is opened from its
 * bytes, a page of it is run through a device, and the draw device paints it into
 * RGBA pixels. The names and the shape are MuPDF's where the two do the same thing.
 *
 * It reads files strangers made. What a page may cost is the context's to say --
 * memory, depth, work, pixels -- and passing any of them ends that page with its
 * own code. Failures are returned, never jumped to. What a page has that pdfkit does
 * not draw is left out, and counted.
 */
#ifndef PK_PDFKIT_H
#define PK_PDFKIT_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    PK_OK = 0,
    PK_E_SYNTAX,        /* not a PDF, or too broken to read */
    PK_E_MEMORY,        /* past the context's byte cap, or none left */
    PK_E_DEPTH,         /* objects or content nested past the cap */
    PK_E_WORK,          /* more steps than the context allows */
    PK_E_STOPPED,       /* the caller said to stop */
    PK_E_PASSWORD,      /* encrypted, and the password is not one of its two */
    PK_E_UNSUPPORTED,   /* encrypted in a way pdfkit does not read */
    PK_E_RANGE,         /* no such page */
    PK_E_SIZE           /* more pixels than the context allows */
} pk_err;

typedef struct {
    size_t   max_bytes;      /* held at once; 0: 256 MiB */
    int      max_depth;      /* 0: 64 */
    size_t   max_pixels;     /* one pixmap's, width times height; 0: 64 million */
    /* Steps of reading and drawing, each a bounded piece of work (an object, an operator,
     * a row), counted from the context's making. A file takes the same number on every
     * machine, so it is refused on all of them or on none; 0: 64 million. */
    uint64_t max_work;
    /* Asked now and then while there is work: not 0, and it ends with PK_E_STOPPED. */
    int    (*stop)(void *ctx);
    void    *stop_ctx;
} pk_limits;

typedef struct pk_context  pk_context;
typedef struct pk_document pk_document;
typedef struct pk_page     pk_page;

typedef struct { double a, b, c, d, e, f; } pk_matrix;
typedef struct { double x0, y0, x1, y1; } pk_rect;
extern const pk_matrix pk_identity;
pk_matrix pk_concat(pk_matrix m, pk_matrix n);          /* m, then n */
pk_matrix pk_scale(double sx, double sy);

/* NULL limits: the defaults. */
pk_context *pk_new_context(const pk_limits *l);
void        pk_drop_context(pk_context *ctx);           /* after everything made with it */
uint64_t    pk_work_done(const pk_context *ctx);
/* The last failure, sticky until taken. */
pk_err      pk_take_error(pk_context *ctx);
size_t      pk_bytes_held(const pk_context *ctx);

/* `data` stays the caller's, and where it is, until the document is dropped.
 * `password` may be NULL. NULL with the reason in *err. */
pk_document *pk_open_document(pk_context *ctx, const uint8_t *data, size_t len, const char *password, pk_err *err);
void         pk_drop_document(pk_document *doc);
int          pk_count_pages(pk_document *doc);

pk_page *pk_load_page(pk_document *doc, int number, pk_err *err);   /* 0 the first */
void     pk_drop_page(pk_page *page);
/* What is shown of it, in points, from (0,0) at the top left, turned as it says. */
pk_rect  pk_bound_page(const pk_page *page);

/* --- devices -------------------------------------------------------------------- */

typedef struct pk_device pk_device;

/* Pixels: RGBA, 8 bits each, not premultiplied, rows of w * 4 bytes. */
typedef struct { int w, h; uint8_t *samples; } pk_pixmap;
pk_pixmap *pk_new_pixmap(pk_context *ctx, int w, int h, pk_err *err);   /* clear */
void       pk_clear_pixmap(pk_pixmap *pix, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
void       pk_drop_pixmap(pk_context *ctx, pk_pixmap *pix);

/* A device that could not be made is NULL, and running a page through it says why. */
/* Draws into `pix`, which outlives it. */
pk_device *pk_new_draw_device(pk_context *ctx, pk_pixmap *pix);
/* Records what is drawn, to be drawn again at any size while the document is open. */
typedef struct pk_display_list pk_display_list;
pk_display_list *pk_new_display_list(pk_context *ctx);
pk_device       *pk_new_list_device(pk_context *ctx, pk_display_list *list);
pk_err           pk_run_display_list(pk_display_list *list, pk_device *dev, pk_matrix ctm);
void             pk_drop_display_list(pk_display_list *list);
void             pk_drop_device(pk_device *dev);

/* The page's content, its annotations after it, through `dev`, from its points
 * (pk_bound_page's) by `ctm`. Whatever is returned, what was drawn before it stands. */
pk_err   pk_run_page(pk_page *page, pk_device *dev, pk_matrix ctm);
/* Things left out of the last run: operators, colour spaces, filters and fonts that are
 * not read, and what was too broken to. */
unsigned pk_page_skipped(const pk_page *page);

/* --- what is not in the file ----------------------------------------------------- */

/* Data pdfkit asks for by name when a page needs it, and keeps no copy of: the faces that
 * stand for fonts that are not embedded ("LiberationSans-Regular" and the eleven others,
 * "NotoSansSymbols2", "NotoSansCJK"), and Adobe's predefined CMaps ("cmaps"). What is
 * answered outlives every document; NULL leaves the text that needed it out. */
typedef const uint8_t *(*pk_data)(void *ctx, const char *name, size_t *len);
void pk_set_data(pk_context *ctx, pk_data find, void *data_ctx);
/* A `find` for pk_set_data: the faces and the CMaps compiled in, and for "NotoSansCJK",
 * which is too large for that (data/noto_sans_cjk_jp.otf), the bytes `data_ctx`
 * holds, or nothing where it is NULL. */
typedef struct { const uint8_t *cjk; size_t cjk_len; } pk_bundle;
const uint8_t *pk_bundled_data(void *data_ctx, const char *name, size_t *len);

#endif /* PK_PDFKIT_H */
