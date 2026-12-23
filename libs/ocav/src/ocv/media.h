/* Shared types for recorded video messages (REQ-162–166, ARCH-110,
 * docs/details/VIDEO-MESSAGES.md): the one frame format every capture backend delivers,
 * the one clock video and audio are stamped with, and the conversions between
 * the frame format and what cameras and screens actually use.
 *
 * The frame format is fixed here, before any backend: planar I420, BT.709
 * limited range, even dimensions. libvpx takes I420 as its own input, so the
 * encoder and the preview never see a camera's native format. */
#ifndef OCV_MEDIA_H
#define OCV_MEDIA_H

#include "ocs/thread.h"
#include <stddef.h>
#include <stdint.h>

#include "ocm/frame.h"   /* the frame itself, shared with the daemon's export */

/* A monotonic clock in microseconds. Video frames and microphone buffers are
 * stamped from it, so neither device's own timestamps have to be trusted. */
int64_t ocv_media_clock_us(void);
/* Wait until the clock reads `at_us` or later, for at most `max_ms` of real
 * time: 1 when it does, 0 when the wait ran out first. What the media threads
 * wait on, so that a clock a test holds holds them too. */
int     ocv_media_clock_wait_until(int64_t at_us, int max_ms);

/* A test's clock. ocv_media_clock_hold() stops it where it reads; from then on
 * it moves only by ocv_media_clock_advance_us(), a step at a time, and the
 * media threads, which wait on it, with it. Unheld, an advance puts the clock
 * `us` further ahead at once, as if that much time had passed. 0 puts back the
 * system's clock, unheld, which is for when nothing that reads it is running.
 * Any thread. */
void    ocv_media_clock_hold(void);
void    ocv_media_clock_advance_us(int64_t us);
/* The earliest time a thread waiting on the held clock waits for, or 0 when
 * none waits: where a test moves the clock next, so the media runs as fast as
 * its threads keep up with it. */
int64_t ocv_media_clock_next_us(void);

/* A thread that captures, encodes, decodes or plays: started as any other. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness and test builds: each such thread is known, so that a step of the
 * held clock can end once every one has done what fell due in it, and a frame of
 * the screen shows the picture due at the time the clock reads. */
int  ocv_media_thread_create_harness(ocs_thread *t, ocs_thread_fn fn, void *arg);
#define ocv_media_thread_create(t, fn, arg) ocv_media_thread_create_harness((t), (fn), (arg))
/* From such a thread, when it has nothing to do and waits other than by
 * ocv_media_clock_wait_until, which says it by itself. */
void ocv_media_idle_harness(void);
/* Return once each has looked at the clock as it stands and found nothing left
 * to do, a picture handed from one to the next included; after five seconds
 * whatever they do. */
void ocv_media_clock_settle_harness(void);
/* Hold the clock at `us`, not where this machine's reads, which is another
 * time on every run. Before anything reads it; nothing when it is held. */
void ocv_media_clock_hold_at_harness(int64_t us);
#else
#define ocv_media_thread_create ocs_thread_create
#endif

/* An I420 frame whose planes live in one allocation (stride == plane width).
 * Returns 0 on success; the frame is zeroed on failure. */
int  ocv_frame_alloc(ocm_frame *f, int width, int height);
void ocv_frame_free(ocm_frame *f);
/* Copy pixels (and pts) from `src` into an allocated frame of the same size. */
void ocv_frame_copy(ocm_frame *dst, const ocm_frame *src);

/* Conversions into I420, BT.709 limited range. `w`, `h` are the source
 * dimensions and must match the destination frame. */
void ocv_i420_from_nv12(ocm_frame *dst, const uint8_t *y, int y_stride,
                       const uint8_t *uv, int uv_stride);
void ocv_i420_from_yuy2(ocm_frame *dst, const uint8_t *src, int stride);
/* BGRA (as Windows and Direct2D order it), 8 bits per channel. */
void ocv_i420_from_bgra(ocm_frame *dst, const uint8_t *src, int stride);
/* RGBA (as a browser's canvas and most cameras elsewhere order it). */
void ocv_i420_from_rgba(ocm_frame *dst, const uint8_t *src, int stride);

/* I420 to BGRA with alpha 255, for the preview and the player. `dst` holds
 * width*height*4 bytes. */
void ocv_i420_to_bgra(const ocm_frame *src, uint8_t *dst, int dst_stride);

/* Scale an I420 frame to another size (bilinear). Used when the encoder steps
 * down resolution while recording. */
void ocv_i420_scale(const ocm_frame *src, ocm_frame *dst);

/* A frame that is a window onto part of another: its planes point into `f`'s at
 * (x, y) with `f`'s strides, so scaling or filling into it draws into `f`. The
 * rectangle must lie inside `f`, with even position and size. 0, or -1. */
int  ocv_i420_view(const ocm_frame *f, int x, int y, int w, int h, ocm_frame *view);
/* Paint every pixel of `f` one colour, given in Y, U and V. */
void ocv_i420_fill(ocm_frame *f, uint8_t y, uint8_t u, uint8_t v);
/* Scale `src` into `dst` keeping its shape, centred, with black bars where the
 * shapes differ -- a window that is resized while it is recorded still fills
 * the one size the recording has. */
void ocv_i420_fit(const ocm_frame *src, ocm_frame *dst);

/* The camera box of a screen recording (REQ-162): a fifth of the frame's width,
 * the camera's shape, a margin of 2% of the width from the edges, in one corner.
 * Even position and size throughout, so it can be a view. */
enum { OCV_CORNER_BR = 0, OCV_CORNER_BL, OCV_CORNER_TR, OCV_CORNER_TL };
void ocv_inset_rect(int fw, int fh, int cw, int ch, int corner, int *x, int *y, int *w, int *h);
/* Draw `cam` into `dst` in that box, with a 2-pixel light border around it. */
void ocv_i420_inset(ocm_frame *dst, const ocm_frame *cam, int corner);

#endif
