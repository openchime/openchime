/* The glyph names pdfkit.glyphs.c holds. */
#ifndef PK_PDFKIT_NAMES_H
#define PK_PDFKIT_NAMES_H

#include <stddef.h>

struct pk_agl { const char *name; unsigned short u; };
extern const struct pk_agl pk_agl[];      /* by name */
extern const int pk_agl_n;
struct pk_afm { short code, width; const char *name; };
extern const struct pk_afm pk_afm_symbol[];   /* ended by a code of -2 */
extern const struct pk_afm pk_afm_dingbat[];

#endif /* PK_PDFKIT_NAMES_H */
