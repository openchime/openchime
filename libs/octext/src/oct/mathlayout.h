#ifndef OCT_MATHLAYOUT_H
#define OCT_MATHLAYOUT_H

/* A formula's source (MARKDOWN.md §1f), the part between its `$$`, laid out
 * for drawing: a small typesetter of our own, for the subset the dialect
 * takes, and for nothing else. Fractions, sub- and superscripts, roots, Greek
 * letters, a few operators and relations, `{}` and `\left( … \right)`.
 * Anything outside that is "unsupported", and the frontend shows the source.
 *
 * It knows no font. It asks the caller how wide a piece of text is at a size,
 * and places every piece from that and from fixed proportions of the size, so
 * the frontend that draws it measures with what it draws with. */

#include <stddef.h>
#include <stdint.h>

enum { OCT_MATH_ITEMS_MAX = 160, OCT_MATH_SRC_MAX = 2000 };

enum {
    OCT_MATH_TEXT = 1,   /* `text` at `size`, its left at x and its baseline at y */
    OCT_MATH_RULE,       /* a filled rectangle: x, y its top left, w by h */
    OCT_MATH_LINE        /* a stroke from (x, y) to (x + w, y + h), `size` thick */
};

/* Every coordinate is from the formula's left edge and its baseline, y
 * growing downward, as on a screen. */
typedef struct {
    uint8_t kind;
    uint8_t italic;     /* TEXT: a variable, set in italic */
    float   size;       /* TEXT: the text's size; LINE: its thickness */
    float   x, y, w, h;
    char    text[32];   /* TEXT: UTF-8 */
} oct_math_item;

typedef struct {
    float w, ascent, descent;   /* ascent above the baseline, descent below */
    int   n;
    oct_math_item item[OCT_MATH_ITEMS_MAX];
} oct_math_box;

/* How wide `utf8` is set at `size`, italic or not, in the caller's units. */
typedef float (*oct_math_measure)(void *user, const char *utf8, float size, int italic);

/* Lay `src` (`len` bytes) out at `size`; `display` for a formula on its own
 * line, whose fractions keep the full size and whose sums, products and
 * integrals are larger. Returns 1 with *out filled, or 0 when the source is
 * outside the subset, or too long or too deep to lay out. */
int oct_math_layout(const char *src, size_t len, float size, int display,
                    oct_math_measure measure, void *user, oct_math_box *out);

#endif
