/*
 * What the tools that make pdfkit's data and its fuzz seeds need of its insides
 * (tools/gen/pdfcmaps.c, tools/nightly/seeds.c), and nothing else does.
 */
#ifndef PK_PDFKIT_TOOLS_H
#define PK_PDFKIT_TOOLS_H

#include "pk/pdfkit.h"

/* A CMap's text as the data file has it, before it is deflated: malloc'd, `*len` long;
 * NULL when it is none. `use` names the one it builds on, or is empty. */
uint8_t *pk_cmap_packed(pk_context *ctx, const uint8_t *text, size_t n, char use[32], size_t *len);
/* Object `num`'s stream as the file has it, its filters not run, while the document is
 * open; NULL when it is no stream. */
const uint8_t *pk_stream_bytes(pk_document *doc, int num, size_t *len);

#endif /* PK_PDFKIT_TOOLS_H */
