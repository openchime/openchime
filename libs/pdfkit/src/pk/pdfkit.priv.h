/* What pdfkit's parts share. */
#ifndef PK_PDFKIT_PRIV_H
#define PK_PDFKIT_PRIV_H

#include "pk/pdfkit.h"

#include <limits.h>
#include <string.h>

/* --- memory (pdfkit.c) ------------------------------------------------------------- */

struct pk_context {
    struct pk_letters *letters;         /* those the draw devices have drawn, for the next page (pdfkit.draw.c) */
    pk_limits lim;
    size_t    held;
    pk_err    err;            /* the first failure since it was taken */
    uint64_t  work;           /* steps taken (pk_ok) */
    pk_data   data; void *data_ctx;
};

/* The failure, kept when it is the first. Returns it. */
pk_err pk_fail(pk_context *ctx, pk_err e);
/* One step of work: whether to go on, with no failure that ends everything, work left
 * and nobody having said stop. Cheap. */
int    pk_ok(pk_context *ctx);
/* `what` in the `n` bytes at `p`, or NULL. (memmem is not everywhere.) */
const uint8_t *pk_find(const uint8_t *p, size_t n, const void *what, size_t wn);
int  pk_spend(pk_context *ctx, size_t pixels);                                     /* the same, for work of that size */

void  *pk_malloc(pk_context *ctx, size_t n);              /* NULL, the failure kept */
void  *pk_calloc(pk_context *ctx, size_t n, size_t size);
void  *pk_realloc(pk_context *ctx, void *p, size_t n);    /* NULL leaves p */
void   pk_free(pk_context *ctx, void *p);

/* Things that live and go together. */
typedef struct pk_arena { pk_context *ctx; struct pk_block *blocks; } pk_arena;
void  *pk_aalloc(pk_arena *a, size_t n);                  /* zeroed */
void   pk_arena_drop(pk_arena *a);

/* A growing run of bytes. */
typedef struct { uint8_t *p; size_t n, cap; } pk_buf;
int  pk_buf_add(pk_context *ctx, pk_buf *b, const void *d, size_t n);   /* 0, or -1 */
int  pk_buf_byte(pk_context *ctx, pk_buf *b, int c);
void pk_buf_drop(pk_context *ctx, pk_buf *b);

/* The same answer on every machine, which libm does not promise. */
double pk_sin(double x);
double pk_cos(double x);
double pk_atan2(double y, double x);       /* radians */
double pk_exp(double x);
double pk_log(double x);
double pk_pow(double x, double y);
double pk_sqrt(double x);
static inline double pk_clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }   /* NaN becomes neither: asked as !(v >= lo) where it matters */
static inline double pk_unit(double v) { return !(v > 0) ? 0 : v > 1 ? 1 : v; }
double pk_floor(double x);
int    pk_int(double v);                   /* toward zero, held to an int, 0 for NaN */

/* --- objects (pdfkit.parse.c) -------------------------------------------------------- */

typedef enum { PK_NULL, PK_BOOL, PK_INT, PK_REAL, PK_NAME, PK_STRING, PK_ARRAY, PK_DICT, PK_STREAM, PK_REF, PK_KEYWORD } pk_type;

typedef struct pk_obj pk_obj;
typedef struct { const char *key; pk_obj *val; } pk_pair;
struct pk_obj {
    uint8_t type;
    union {
        int64_t i;
        double  r;
        struct { char *s; size_t n; } str;                  /* NAME (NUL-ended) and STRING, KEYWORD */
        struct { pk_obj **v; int n; } arr;
        struct { pk_pair *v; int n; const uint8_t *data; size_t len; int num, gen; } dict;   /* a STREAM's raw bytes too */
        struct { int num, gen; } ref;
    } u;
};

typedef struct { const uint8_t *p, *end; pk_document *doc; pk_arena *a; int num, gen; int depth; int content; } pk_lex;
/* The next object, NULL at the end. In content, what is no object is a KEYWORD. */
pk_obj *pk_parse(pk_lex *l);
int     pk_is_white(int c);
int     pk_is_delim(int c);

pk_obj *pk_resolve(pk_document *d, pk_obj *o);              /* through references; never NULL */
pk_obj *pk_get(pk_document *d, pk_obj *dict, const char *key);            /* resolved; a NULL object when absent */
pk_obj *pk_get2(pk_document *d, pk_obj *dict, const char *key, const char *abbr);
pk_obj *pk_at(pk_document *d, pk_obj *arr, int i);
static inline int pk_is(const pk_obj *o, pk_type t) { return o->type == t; }
static inline int pk_isdict(const pk_obj *o) { return o->type == PK_DICT || o->type == PK_STREAM; }
static inline int pk_isnum(const pk_obj *o) { return o->type == PK_INT || o->type == PK_REAL; }
static inline int pk_len(const pk_obj *o) { return o->type == PK_ARRAY ? o->u.arr.n : 0; }
double  pk_num(const pk_obj *o);                            /* 0 for what is none */
int     pk_toint(const pk_obj *o, int none);
int     pk_name_is(const pk_obj *o, const char *s);
const char *pk_name(const pk_obj *o);                       /* "" for what is none */
int     pk_numbers(pk_document *d, pk_obj *arr, double *v, int n);        /* how many it has, at most n */
int     pk_matrix_of(pk_document *d, pk_obj *arr, pk_matrix *m);          /* 1 when it is one */
int     pk_rect_of(pk_document *d, pk_obj *arr, pk_rect *r);              /* 1, put the right way round */

/* --- the document --------------------------------------------------------------------- */

typedef struct { uint8_t kind; int gen; int64_t off; pk_obj *obj; uint8_t busy; } pk_xref;   /* kind 0 free, 1 at off, 2 in stream off's index gen */
typedef struct pk_cached { struct pk_cached *next; const void *key; int kind; void *val; } pk_cached;

struct pk_document {
    pk_context *ctx;
    pk_arena    a;
    const uint8_t *data; size_t len;
    pk_xref    *xref; int n_xref;
    pk_obj     *trailer, *root;
    int         repaired;
    /* encryption: 0 none, else the key and how streams and strings are read */
    int         crypt, key_len, aes_stm, aes_str, plain_meta, v;     /* aes 0 RC4, 1 AES-128, 2 AES-256, -1 as they are */
    uint8_t     key[32];
    pk_obj     *encrypt;
    pk_obj    **pages; int n_pages;
    pk_cached  *cache;                  /* fonts, colour spaces: by the object they came from */
    uint8_t    *oc_off; int n_oc_off;   /* optional content groups that are off, by object number */
};
void *pk_cache_get(pk_document *d, const void *key, int kind);
void  pk_cache_put(pk_document *d, const void *key, int kind, void *val);
int   pk_repair(pk_document *d);
pk_err pk_crypt_open(pk_document *d, const char *password);
/* `n` bytes decrypted for object `num` `gen` into the arena: the length, or -1. */
long  pk_decrypt(pk_document *d, int num, int gen, int aes, const uint8_t *in, size_t n, uint8_t **out);

struct pk_page {
    pk_document *doc;
    pk_obj  *obj;
    pk_rect  box;                       /* the crop box, in user space */
    int      rotate;                    /* 0, 90, 180, 270 */
    double   unit;
    unsigned skipped;
};

/* --- streams (pdfkit.filter.c) ----------------------------------------------------------- */

/* What an image filter said of its own output; components 0 when it was none. */
typedef struct { int w, h, n, bpc; int jpx; int cmyk_inverted; uint8_t *alpha; } pk_imginfo;
/* A stream's bytes, every filter undone, the caller's to pk_free; NULL when they cannot be.
 * `info` may be NULL. `want` stops it once there are that many (0: all). */
uint8_t *pk_load_stream(pk_document *d, pk_obj *stm, size_t want, size_t *len, pk_imginfo *info);
/* One run of filters over bytes in hand (an inline image's). */
uint8_t *pk_run_filters(pk_document *d, pk_obj *dict, const uint8_t *in, size_t n, size_t want, size_t *len, pk_imginfo *info);
/* Each decodes onto `out`: 0, or -1 with what it had. */
int pk_flate(pk_context *ctx, const uint8_t *in, size_t n, size_t want, pk_buf *out);
int pk_lzw(pk_context *ctx, const uint8_t *in, size_t n, int early, size_t want, pk_buf *out);
typedef struct { int k, cols, rows, black_is1, align, eol; size_t *used; } pk_ccitt_params;
int pk_ccitt(pk_context *ctx, const uint8_t *in, size_t n, const pk_ccitt_params *p, pk_buf *out);
int pk_jbig2(pk_context *ctx, const uint8_t *in, size_t n, const uint8_t *globals, size_t gn, pk_buf *out);
int pk_dct(pk_context *ctx, const uint8_t *in, size_t n, int transform, pk_buf *out, pk_imginfo *info);
int pk_jpx(pk_context *ctx, const uint8_t *in, size_t n, pk_buf *out, pk_imginfo *info);

/* --- functions and colour (pdfkit.color.c) -------------------------------------------------- */

#define PK_MAXN 32                      /* components of a colour, inputs of a function */
typedef struct pk_func pk_func;
pk_func *pk_load_func(pk_document *d, pk_obj *o);              /* NULL when it is none */
void     pk_eval(const pk_func *f, const double *in, int n_in, double *out, int n_out);
int      pk_func_outs(const pk_func *f);

typedef enum { PK_CS_GRAY, PK_CS_RGB, PK_CS_CMYK, PK_CS_CALGRAY, PK_CS_CALRGB, PK_CS_LAB, PK_CS_INDEXED, PK_CS_SEP, PK_CS_PATTERN } pk_cskind;
typedef struct pk_cs {
    pk_cskind kind;
    int n;
    struct pk_cs *base;                 /* INDEXED, SEP, PATTERN (or NULL) */
    int hival; uint8_t *table;          /* INDEXED */
    pk_func *tint; int none, all;       /* SEP, DeviceN */
    double white[3], gamma[3], mat[9], range[4];
} pk_cs;
extern const pk_cs pk_gray, pk_rgb, pk_cmyk;
const pk_cs *pk_load_cs(pk_document *d, pk_obj *o, pk_obj *res);     /* NULL when it is none */
void pk_cs_initial(const pk_cs *cs, double *c);
void pk_to_rgb(const pk_cs *cs, const double *c, float rgb[3]);
void pk_cs_decode(const pk_cs *cs, int bpc, double *dec);             /* an image's default Decode */

/* --- paths (pdfkit.path.c) --------------------------------------------------------------------- */

enum { PK_MOVE, PK_LINE, PK_CURVE, PK_CLOSE };
typedef struct { pk_context *ctx; uint8_t *cmd; double *xy; int n_cmd, n_xy, cap_cmd, cap_xy; double cx, cy, sx, sy; const void *face; int gid; } pk_path;
void pk_moveto(pk_path *p, double x, double y);
void pk_lineto(pk_path *p, double x, double y);
void pk_curveto(pk_path *p, double x1, double y1, double x2, double y2, double x3, double y3);
void pk_closepath(pk_path *p);
void pk_rectto(pk_path *p, double x, double y, double w, double h);
void pk_path_clear(pk_path *p);
void pk_path_drop(pk_path *p);
int  pk_path_add(pk_path *to, const pk_path *from, pk_matrix m);
typedef struct { double width; int cap, join; double miter; double dash[16]; int n_dash; double phase; } pk_stroke;
/* The outline of `p` stroked in its own space and then by `m`, for a nonzero fill. */
int  pk_stroke_path(const pk_path *p, const pk_stroke *s, pk_matrix m, pk_path *out);
pk_rect pk_bound_path(const pk_path *p, pk_matrix m);

static inline void pk_apply(pk_matrix m, double x, double y, double *ox, double *oy) { *ox = m.a * x + m.c * y + m.e; *oy = m.b * x + m.d * y + m.f; }
pk_matrix pk_invert(pk_matrix m, int *ok);
pk_rect   pk_rect_by(pk_rect r, pk_matrix m);
pk_rect   pk_intersect(pk_rect a, pk_rect b);
static inline int pk_rect_empty(pk_rect r) { return !(r.x1 > r.x0 && r.y1 > r.y0); }

/* --- rasterising (pdfkit.raster.c) ---------------------------------------------------------------- */

typedef struct { int x0, y0, x1, y1; } pk_irect;
pk_irect pk_iround(pk_rect r);
pk_irect pk_iand(pk_irect a, pk_irect b);
/* Coverage 0..255 over `box`, rows of its width. */
typedef struct { pk_irect box; uint8_t *v; } pk_mask;
/* `p` (by `m`) filled, within `clip`, onto a new mask no larger than it needs; 0, or -1.
 * An empty one has v NULL. */
int pk_fill_mask(pk_context *ctx, const pk_path *p, pk_matrix m, int evenodd, pk_irect clip, pk_mask *out);

/* --- images, shadings, devices ---------------------------------------------------------------------- */

typedef struct {
    int w, h;
    int n;                              /* 3 RGB, 1 a stencil (255 paints) */
    uint8_t *px;
    uint8_t *alpha; int aw, ah;         /* its soft or stencil mask, its own size; or NULL */
    int interpolate;
} pk_image;
void pk_drop_image(pk_context *ctx, pk_image *im);
void pk_forget_letters(pk_context *ctx);                                /* before the faces they are of go */

typedef struct pk_shade pk_shade;
pk_shade *pk_load_shade(pk_document *d, pk_obj *o, pk_obj *res);
/* Its colour at each pixel of `box`, RGBA with alpha 0 where it paints nothing, by `m`
 * from its space to the pixels. 0, or -1. */
int pk_paint_shade(pk_context *ctx, const pk_shade *s, pk_matrix m, pk_irect box, uint8_t *rgba, int background);
int pk_shade_bbox(const pk_shade *s, pk_rect *r);

typedef enum { PK_BM_NORMAL, PK_BM_MULTIPLY, PK_BM_SCREEN, PK_BM_OVERLAY, PK_BM_DARKEN, PK_BM_LIGHTEN, PK_BM_DODGE, PK_BM_BURN, PK_BM_HARD, PK_BM_SOFT,
               PK_BM_DIFFERENCE, PK_BM_EXCLUSION, PK_BM_HUE, PK_BM_SATURATION, PK_BM_COLOR, PK_BM_LUMINOSITY } pk_blend;

/* What paint is laid down: a plain colour or a shading. */
typedef struct { float rgb[3]; double alpha; pk_blend blend; } pk_paint;

struct pk_device {
    pk_context *ctx;
    /* With a pen, the line it draws along the path; widened by the device, at the size it draws at. */
    void (*fill_path)(pk_device *, const pk_path *, int evenodd, const pk_stroke *pen, pk_matrix, const pk_paint *);
    void (*clip_path)(pk_device *, const pk_path *, int evenodd, const pk_stroke *pen, pk_matrix);
    void (*pop_clip)(pk_device *);
    void (*fill_image)(pk_device *, const pk_image *, pk_matrix, const pk_paint *);     /* a stencil takes the paint's colour */
    void (*fill_shade)(pk_device *, const pk_shade *, pk_matrix, const pk_paint *, int background);
    void (*begin_group)(pk_device *, pk_rect box, int isolated, int knockout, double alpha, pk_blend);
    void (*end_group)(pk_device *);
    /* What is drawn until the end is a mask; then everything is seen through it until pop_clip. */
    void (*begin_mask)(pk_device *, pk_rect box, int luminosity, const float backdrop[3]);
    void (*end_mask)(pk_device *, const uint8_t transfer[256]);                          /* NULL: as it is */
    /* A pattern's cell, drawn once and laid over `area`, every (xstep, ystep) of its space. */
    int  (*begin_tile)(pk_device *, pk_rect area, pk_rect cell, double xstep, double ystep, pk_matrix);   /* 1: draw it; 0: nothing is needed */
    void (*end_tile)(pk_device *);
    void (*drop)(pk_device *);
};

/* --- fonts (pdfkit.font.c and the readers) --------------------------------------------------------------- */

/* Outlines by glyph, from whichever reader made it. Units: 1 is the em. */
typedef struct pk_face pk_face;
struct pk_face {
    pk_context *ctx;
    int  n_glyphs;
    int  (*outline)(pk_face *, int gid, pk_path *out);                  /* 0, or -1 */
    double (*advance)(pk_face *, int gid);                              /* -1 when it has none */
    int  (*by_name)(pk_face *, const char *name);                       /* 0 for none */
    int  (*by_unicode)(pk_face *, uint32_t u);
    int  (*by_code)(pk_face *, int code);                               /* its own encoding; 0 for none */
    int  (*by_cid)(pk_face *, int cid);                                 /* a CID-keyed CFF's; the cid itself otherwise */
    int  symbolic_cmap;                                                 /* TrueType: has a (3,0) table */
    void (*drop)(pk_face *);
    void *u;
};
pk_face *pk_truetype_open(pk_context *ctx, const uint8_t *d, size_t n, int index);   /* `d` outlives it */
pk_face *pk_cff_open(pk_context *ctx, const uint8_t *d, size_t n);
pk_face *pk_type1_open(pk_context *ctx, const uint8_t *d, size_t n);
pk_face *pk_opentype_cff(pk_context *ctx, const uint8_t *d, size_t n);               /* an OTTO file's CFF table */

extern const char *const pk_standard_names[256], *const pk_winansi_names[256], *const pk_macroman_names[256];
uint32_t pk_name_unicode(const char *glyph);                           /* 0 when it names none */
const char *pk_std_string(int sid);                                    /* CFF's standard strings */

typedef struct pk_cmap pk_cmap;
pk_cmap *pk_load_cmap(pk_document *d, pk_obj *o);                       /* a name or a stream */
pk_cmap *pk_named_cmap(pk_document *d, const char *name);
pk_cmap *pk_read_cmap(pk_context *c, pk_arena *a, pk_document *d, const uint8_t *p, size_t n, const char *use[1]);   /* its text; `use` names the one it builds on */
size_t   pk_pack_cmap(pk_context *c, const pk_cmap *m, const char *use, pk_buf *out);                              /* as the data file has it */
/* What each code says in Unicode, by a ToUnicode map or a CJK collection's: 0 for none. */
uint32_t *pk_cmap_unicode(pk_document *d, const pk_cmap *m, int from_codes, int *n);
int  pk_cmap_next(const pk_cmap *m, const uint8_t **p, const uint8_t *end, uint32_t *code, int *cid);   /* its byte length */
int  pk_cmap_vertical(const pk_cmap *m);

typedef struct pk_font pk_font;
struct pk_font {
    int type3, cid, vertical;
    pk_face *face;
    double  width[256];                 /* a simple font's, in ems; -1 unsaid */
    int     gid[256];                   /* from 1 << 24 on, the second face's */
    const char *names[256];
    pk_cmap *cmap;
    double  dw, dwy, dw1;
    struct { int from, to; double w; } *w; int n_w;                 /* CIDs' widths */
    struct { int from, to; double w1, vx, vy; } *w2; int n_w2;
    uint16_t *cid2gid; int n_cid2gid; int by_unicode;
    uint32_t *cid2uni; int n_cid2uni;
    int     substitute;                 /* drawn to the widths the file gives */
    pk_face *symbols;                   /* a second face, for what the first has not */
    pk_face *third;                                           /* and of what those have not */
    pk_matrix t3m; pk_obj *procs, *t3res;
};
/* Which face a simple font's glyph is of: a gid past PK_SECOND is of the second, past twice it of the third. */
#define PK_SECOND (1 << 24)
static inline pk_face *pk_face_of(const pk_font *f, int *gid) { int k = *gid / PK_SECOND; *gid %= PK_SECOND; return k == 2 ? f->third : k == 1 ? f->symbols : f->face; }
pk_font *pk_load_font(pk_document *d, pk_obj *o);                        /* never freed but with the document */

/* --- the interpreter ------------------------------------------------------------------------------------------ */
int pk_oc_hidden(pk_document *d, pk_obj *oc, int depth);                /* optional content that is off */

#endif /* PK_PDFKIT_PRIV_H */
