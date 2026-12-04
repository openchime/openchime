/* The capture interface (REQ-163, ARCH-110, docs/details/VIDEO-MESSAGES.md §3): cameras,
 * and screens and windows. One interface for every platform; every backend
 * delivers ocm_frame (planar I420, BT.709 limited range, even dimensions) stamped
 * from ocv_media_clock_us(). */
#ifndef OCV_CAPTURE_H
#define OCV_CAPTURE_H

#include "ocv/media.h"

enum {
    OCV_CAP_OK       =  0,
    OCV_CAP_DENIED   = -1,    /* the operating system blocks the camera */
    OCV_CAP_NODEVICE = -2,
    OCV_CAP_BUSY     = -3,    /* another application holds it */
    OCV_CAP_FAILED   = -4,
    OCV_CAP_GONE     = -5,    /* what was being captured went away: a window closed */
};

/* What a device is. */
enum { OCV_SOURCE_CAMERA = 0, OCV_SOURCE_SCREEN, OCV_SOURCE_WINDOW };

typedef struct {
    char id[256];            /* backend-specific; pass to ocv_capture_open */
    char name[128];          /* UTF-8, for a picker */
    int  kind;               /* OCV_SOURCE_* */
} ocv_capture_device;

typedef struct ocv_capture ocv_capture;

/* What a backend provides. The front functions below pick one and forward. */
typedef struct {
    int  (*list)(ocv_capture_device *out, int cap);
    void *(*open)(const char *device_id, int want_w, int want_h, int want_fps, int *err);
    int  (*start)(void *impl);
    int  (*next)(void *impl, ocm_frame *f, int timeout_ms);
    void (*stop)(void *impl);
    void (*close)(void *impl);
} ocv_capture_backend;

/* The devices available, at most `cap`. Returns the count or a negative OCV_CAP_*. */
int  ocv_capture_list(ocv_capture_device *out, int cap);
/* Open a device (NULL or "" for the default) asking for a size and rate; the
 * backend delivers the nearest it has, scaled to even dimensions. NULL on
 * failure with `*err` set to an OCV_CAP_* code. */
ocv_capture *ocv_capture_open(const char *device_id, int want_w, int want_h, int want_fps, int *err);
int  ocv_capture_start(ocv_capture *c);
/* Wait up to `timeout_ms` for the next frame: 1 with `f` filled (its planes stay
 * valid until the next call), 0 on timeout, a negative OCV_CAP_* on error. */
int  ocv_capture_next(ocv_capture *c, ocm_frame *f, int timeout_ms);
void ocv_capture_stop(ocv_capture *c);
/* Release the device at once (REQ-166). */
void ocv_capture_close(ocv_capture *c);

/* Screens and windows (REQ-162): listed apart from the cameras, monitors first.
 * Returns the count, 0 where screen capture is not available. */
int  ocv_capture_list_screens(ocv_capture_device *out, int cap);
/* Open a screen or window. Frames come at one size for the whole capture: the
 * source's shape fitted inside max_w×max_h when it opened, even; a window that
 * is resized later is fitted into that size. A screen backend reports a frame
 * only when something changed, and this front end repeats the last one so that
 * frames still arrive at `fps` while nothing moves. */
ocv_capture *ocv_capture_open_screen(const char *device_id, int max_w, int max_h, int fps, int *err);

/* The backends. `OPENCHIME_DEV_CAPTURE=synthetic|denied` selects the synthetic
 * ones; otherwise the platform's. `synthetic-camera` makes only the camera
 * synthetic, so a real screen can be recorded with a known picture in its box. */
extern const ocv_capture_backend ocv_capture_synthetic;
extern const ocv_capture_backend ocv_capture_denied;
/* A synthetic screen: 2560×1600 of text-like stripes that change five times a
 * second, so fitting and the repeating of still frames are exercised.
 * `OPENCHIME_DEV_SCREEN_GONE_MS` makes it go away after that long. */
extern const ocv_capture_backend ocv_capture_synthetic_screen;
/* Makes the open synthetic screen go away at its next frame, as a closed window
 * does: for a test that must choose the moment rather than a time from open. */
void ocv_capture_synthetic_screen_go_away(void);
/* NULL where this platform's backend is not built yet. */
const ocv_capture_backend *ocv_capture_platform(void);
const ocv_capture_backend *ocv_capture_screen_platform(void);

/* Why the last open or read failed, in words a log can carry: the step and the
 * platform's code ("SetCurrentMediaType NV12: 0xC00D5212"). "" when nothing has
 * failed. Not thread-safe; for crumbs and diagnostics. */
const char *ocv_capture_detail(void);
void        ocv_capture_set_detail(const char *fmt, ...);

/* The synthetic pattern's frame number, read back from the counter blocks in a
 * (decoded) frame's top row, or -1 if the blocks are unreadable. */
int ocv_capture_synthetic_frame_number(const ocm_frame *f);

#endif
