/*
 * sdltext — the DirectWrite backend's constructor (Windows only).
 *
 * The portable API (sdltext.h) never names a platform type; creation is where
 * a client chooses its backend, so the constructor lives here.
 *
 * Pixels leave through a SINK: st_draw rasterizes the layout (premultiplied
 * BGRA, grayscale-antialiased — the mode the client has always used) and
 * hands the buffer to the sink, which uploads it wherever presentation
 * happens (an SDL texture, a test's memory buffer). The raster surface is
 * chosen over per-glyph GPU drawing because it was measured (spike 3): a WIC
 * software target rasters a styled transcript line in ~0.3 ms, while a DC
 * render target pays a ~3 ms GDI-interop tax per layout.
 */

#ifndef ST_SDLTEXT_WIN32_H
#define ST_SDLTEXT_WIN32_H

#include "st/sdltext.h"

/* `sink` may be NULL for a context used only to measure and hit-test. */
st_ctx *st_dwrite_create(const st_sink *sink);

/* Is `family` (UTF-8) actually installed? DirectWrite silently substitutes for
 * a missing one, so callers that care must ask. */
int st_dwrite_family_present(st_ctx *, const char *family);

#endif /* ST_SDLTEXT_WIN32_H */
