/* The lightbox: images and videos shown full size, one after another, and documents page by page. */
#ifndef OCG_LIGHTBOX_H
#define OCG_LIGHTBOX_H

#include "ocg/ui.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/msgtext.h"

/* The media the expanded view pages through: every attachment of the open
 * conversation's loaded messages that the transcript draws as media -- an image
 * or a video message, not reclaimed -- in posting order, and within a message
 * in its order. Fills up to `max`; returns the count. */
typedef struct { const oca_attachment *at; const oca_msg *msg; int video; } ocg_lb_item;

/* The expanded view pages through the open conversation's media: its place in
 * that sequence as last drawn (0-based, of g_lb_n), and the arrows' rects. */
int       ocg_lightbox_lb_i(void);
ocg_rectf ocg_lightbox_lb_prev(void);
ocg_rectf ocg_lightbox_lb_next(void);
ocg_rectf ocg_lightbox_lb_img(void);

/* The expanded image: the full bitmap fitted to the window over a dimmed
 * backdrop. Drawn last so nothing overlaps it. */
int ocg_lightbox_lb_items(ocg_lb_item *out, int max);
int ocg_lightbox_lb_index(const ocg_lb_item *it, int n);
/* The previous (-1) or next (+1) item; at either end, nothing. */
void ocg_lightbox_lb_step(int d);
/* A video message on screen in the view: the existing player opens it. */
void ocg_lightbox_lb_play(ocg_window *hwnd);
void ocg_lightbox_draw_lightbox(ocg_gfx *rt, float W, float H);

/* The document open in the view, a page at a time (lightbox.pages.c): the PDF
 * ocg_ui_lightbox names in the open conversation, or NULL when that is an image. */
const oca_attachment *ocg_lightbox_pdf(void);
void ocg_lightbox_pdf_draw(ocg_gfx *rt, const oca_attachment *at, float W, float H, ocg_rectf *prev, ocg_rectf *next, ocg_rectf *page);
void ocg_lightbox_pdf_step(int d);
/* What has been asked for and not come is put right when the workspace on screen, or what the
 * viewer shows, is another: called before each frame is drawn and each tick. */
void ocg_lightbox_watch(void);
/* A key or a click the document takes: 1, else 0. */
int  ocg_lightbox_pdf_key(int key);
int  ocg_lightbox_pdf_click(ocg_window *hwnd, float x, float y);

#endif /* OCG_LIGHTBOX_H */
