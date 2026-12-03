/* sdltext's browser backend: the page's 2D canvas measures and rasters text
 * (docs/details/WEB.md). Pixels leave through the sink, as from every backend. */
#ifndef ST_SDLTEXT_WEB_H
#define ST_SDLTEXT_WEB_H
#include "st/sdltext.h"
st_ctx *st_canvas_create(const st_sink *sink);
#endif
