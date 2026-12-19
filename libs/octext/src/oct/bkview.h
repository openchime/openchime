/* What a client shows of a data table and a chart (blocks.h's data_table and
 * data_visualization): the rows a page holds once filtered and sorted, and
 * where each bar, point and slice goes in a box. Pure: no drawing, no
 * state; the terminal and desktop clients draw what these say. */
#ifndef OCT_BKVIEW_H
#define OCT_BKVIEW_H

#include <stddef.h>

#include "oct/blocks.h"

/* ---- a data table ----------------------------------------------------------- */

/* Whether column `col` sorts by number: every row's cell under the header
 * is a raw_number. Else it sorts by its words, ignoring case. */
int oct_bk_table_numeric(const oct_bk_block *b, size_t col);

/* The rows a person sees: those under the header whose cells hold `filter`
 * (ignoring case; NULL or "" all of them), sorted by column `sort_col`
 * (-1 as sent; `desc` the other way, equal rows kept in the order sent),
 * then page `page` of them (from 0), page_size a page. Their indexes into
 * b->cells go in `out`, up to `cap`; how many is returned. How many rows
 * matched, and so how many pages there are, in *n_match and *n_pages
 * (either may be NULL); a page past the last is empty. */
size_t oct_bk_table_view(const oct_bk_block *b, const char *filter, int sort_col, int desc, size_t page,
                         size_t *out, size_t cap, size_t *n_match, size_t *n_pages);

/* ---- a chart ------------------------------------------------------------------ */

typedef struct { float x, y, w, h; } oct_bk_box;

/* The values' range on a bar, area or line chart's axis: always holding 0,
 * and never empty (a flat chart is 0 to 1, or its value to 0). */
void oct_bk_chart_range(const oct_bk_chart *c, double *lo, double *hi);

/* Where the axis's 0 is, as y in `box` (y grows down). */
float oct_bk_chart_zero(const oct_bk_chart *c, oct_bk_box box);

/* A bar chart's bar for series `s` at category `k`: categories share the
 * width equally, each one's series side by side in its middle 80%, the bar
 * running from the zero line to its value. 0, or -1 when there is no such bar. */
int oct_bk_chart_bar(const oct_bk_chart *c, size_t s, size_t k, oct_bk_box box, oct_bk_box *out);

/* An area or line chart's point for series `s` at category `k`: x the
 * middle of the category's share, y its value. 0, or -1. */
int oct_bk_chart_point(const oct_bk_chart *c, size_t s, size_t k, oct_bk_box box, float *x, float *y);

/* A pie's slices: each segment's start and sweep as fractions of a turn,
 * clockwise from the top, in the order sent; they sum to one. How many,
 * up to `cap`; 0 when it is not a pie or its values sum to nothing. */
size_t oct_bk_pie_slices(const oct_bk_chart *c, double *start, double *sweep, size_t cap);

#endif
