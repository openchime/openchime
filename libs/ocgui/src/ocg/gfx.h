/*
 * gfx — portable drawing primitives for the graphical clients over an
 * SDL3 renderer (REQ-200; companion to sdltext, ARCH-106).
 *
 * The shapes here are exactly the ones the client draws — fills, rounded
 * rects and their strokes, lines, axis-aligned clips, textures (avatars,
 * thumbnails, rasterized text) and the Lucide stroke icons — not a general
 * vector API. SDL has no rounded rect, no path stroking and no bezier; this
 * layer tessellates those to triangles once, so the application layer above
 * it never meets SDL_RenderGeometry.
 *
 * Coordinates are DIPs; ocg_gfx_set_scale (DPI x zoom) maps them to pixels at
 * the seam, the same arrangement sdltext uses, so the scene code stays
 * scale-free. This header names no SDL type beyond an opaque forward
 * declaration — the application layer includes this, never SDL.h.
 */

#ifndef OCG_GFX_H
#define OCG_GFX_H

#include <stddef.h>
#include <stdint.h>

typedef struct SDL_Renderer SDL_Renderer;

typedef struct ocg_gfx     ocg_gfx;
typedef struct ocg_gfx_tex ocg_gfx_tex;

typedef struct { float x, y, w, h; } ocg_gfx_rect;

ocg_gfx  *ocg_gfx_create(SDL_Renderer *);
void  ocg_gfx_destroy(ocg_gfx *);
void  ocg_gfx_set_scale(ocg_gfx *, float scale);
/* Where (0,0) is, in DIPs: every shape, clip, texture and icon after this is
 * drawn that far from the target's own origin. The graphical client draws its
 * scene below its top bar this way, so the scene keeps its own coordinates. */
void  ocg_gfx_set_origin(ocg_gfx *, float x, float y);
float ocg_gfx_scale(const ocg_gfx *);

/* One frame: clear, draw, present. */
void ocg_gfx_begin(ocg_gfx *, uint32_t clear_rgb);
void ocg_gfx_end(ocg_gfx *);

void ocg_gfx_fill        (ocg_gfx *, ocg_gfx_rect r, uint32_t rgb, float a);
void ocg_gfx_fill_round  (ocg_gfx *, ocg_gfx_rect r, float radius, uint32_t rgb, float a);
void ocg_gfx_stroke_round(ocg_gfx *, ocg_gfx_rect r, float radius, float w, uint32_t rgb, float a);
void ocg_gfx_line        (ocg_gfx *, float x0, float y0, float x1, float y1,
                      float w, uint32_t rgb, float a);
/* A convex polygon, its `n` corners in order as x,y pairs (DIPs): a chart's
 * wedges and the bands of its areas. */
void ocg_gfx_fill_poly(ocg_gfx *, const float *xy, int n, uint32_t rgb, float a);

/* Center + radii, DIPs — presence dots, avatar discs, radio marks. */
void ocg_gfx_ellipse       (ocg_gfx *, float cx, float cy, float rx, float ry,
                        uint32_t rgb, float a);
void ocg_gfx_ellipse_stroke(ocg_gfx *, float cx, float cy, float rx, float ry,
                        float w, uint32_t rgb, float a);

/* Axis-aligned clip stack; a push intersects with the current clip, matching
 * how nested Direct2D clips composed in the client. */
void ocg_gfx_clip_push(ocg_gfx *, ocg_gfx_rect r);
void ocg_gfx_clip_pop (ocg_gfx *);

ocg_gfx_tex *ocg_gfx_tex_create_text(ocg_gfx *, const void *bgra_premul, int stride,
                             int w, int h);
void     ocg_gfx_tex_destroy(ocg_gfx_tex *);
/* radius > 0 rounds the corners (avatars); the texture is mapped onto the
 * rounded polygon by UV, not clipped, so edges stay antialias-free but
 * geometry-exact at any scale. `a` multiplies the texture's own alpha. */
void     ocg_gfx_tex_draw(ocg_gfx *, ocg_gfx_tex *, ocg_gfx_rect dst, float radius, float a);
/* Cover-fit: draw the rounded `shape` (a circle when radius reaches half its
 * side) sampling the texture as if it filled `map` — the enlarged, centered
 * rect a crop computes. The shape's geometry is exact; the overflow is what
 * gets cropped, which is what an avatar disc is. */
void     ocg_gfx_tex_draw_shaped(ocg_gfx *, ocg_gfx_tex *, ocg_gfx_rect shape, float radius,
                             ocg_gfx_rect map, float a);

/* A Lucide icon (libs/ocplat/src/ocp/icons.h), stroke-tessellated: beziers
 * flattened, the polyline expanded to `stroke_w` DIPs with round caps and
 * joins. `box` is fitted preserving the 24x24 viewBox aspect. */
void ocg_gfx_icon(ocg_gfx *, int icon_id, ocg_gfx_rect box, float stroke_w,
              uint32_t rgb, float a);

/* Draw into a picture instead of the window: begin points the renderer at a
 * fresh `w` x `h` pixel target, cleared to `clear_rgb`, with the same scale;
 * end reads it back as straight RGBA into `rgba` (w*h*4 bytes) and points the
 * renderer at the window again. Nothing reaches the screen, which is what lets
 * a table be turned into an image without a frame flashing. Returns 0 when
 * the renderer cannot (the target or the read failed). */
int ocg_gfx_target_begin(ocg_gfx *, int w, int h, uint32_t clear_rgb);
int ocg_gfx_target_end(ocg_gfx *, void *rgba);

#endif /* OCG_GFX_H */
